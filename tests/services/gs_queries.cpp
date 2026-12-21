#include "services/gs_queries.hpp"

#include <cstring>
using namespace ps5;

namespace {
struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 1024> bytes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= bytes.size() || out.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + address, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address >= bytes.size() || in.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + address, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    template<class T> void put(size_t address, const T& data) {
        std::memcpy(bytes.data() + address, &data, sizeof(data));
    }
};
void check(bool ok) {
    if (!ok) throw std::logic_error("gs query assertion");
}
}

int main() {
    Memory m;
    constexpr size_t header = 64, cx = 192, specials = 256, out = 512;
    auto reject = [&](auto fn) {
        auto before = m.bytes;
        try { fn(); }
        catch (const std::runtime_error&) { check(before == m.bytes); return; }
        throw std::logic_error("unexpected GS success");
    };
    auto payload = [&](uint32_t expected) {
        const auto sentinel = m.bytes[out + 4];
        check(!services::gs_query("ICkECTBxrMw", m, {.rdi=out,.rsi=header}, 0));
        check(!std::memcmp(m.bytes.data() + out, &expected, 4) && m.bytes[out + 4] == sentinel);
    };
    payload(0);
    m.bytes[header + 91] = 2;
    reject([&] { payload(0); });
    m.put(header + 24, uint64_t(cx));
    m.put(cx, std::array<uint32_t, 4>{0x1c2, 3, 0x1c2, 0xff02});
    payload(8);
    m.put(cx + 12, uint32_t(4));
    payload(0);
    auto run = [&](uint64_t address, uint64_t budget, float factor, uint64_t dst = 512) {
        check(!services::gs_query("NKIzURsgV7I", m, {.rdi=dst,.rsi=address,.rdx=budget}, factor));
    };
    auto expect = [&](uint64_t budget, float factor, uint32_t alloc, uint32_t rsrc) {
        run(uint32_t(budget) == 0 || budget == UINT64_MAX ? 0 : header, budget, factor);
        const std::array<uint32_t, 4> expected{0x260, alloc, 0x81, rsrc};
        check(!std::memcmp(m.bytes.data() + out, expected.data(), sizeof(expected)));
    };
    expect(0x100000000ull, 1, 0, 0);
    expect(UINT64_MAX, 1, 0x7ff, 0x7f0000);
    reject([&] { run(header, 1, 1); });
    m.put(header + 40, uint64_t(specials));
    reject([&] { run(header, 1, 1); });
    // AnyPS5 7251c7a8 tests/GsOversubscription.cpp vertex and export bounds.
    m.bytes[header + 91] = 5;
    m.put(cx, std::array<uint32_t, 10>{0x291,4096,0x2d3,4,0x1b1,12,0x207,0,0x1ff,64});
    expect(1u << 20, 0.5f, 0x3ff, 0x7f0000);
    expect(64, 0.5f, 0, 0);
    reject([&] { run(header, 1u << 20, -2); });
    reject([&] { run(header, 1u << 20, std::nanf("")); });
    m.put(cx, std::array<uint32_t, 10>{0x291,16384,0x2d3,8,0x1b1,0,0x207,7 << 21,0x1ff,64});
    m.put(specials + 12, uint32_t(1u << 22));
    expect(1u << 20, 0.75f, 0x7ff, 0x5f0000);
    expect(1u << 20, 4, 0x7ff, 0x7f0000);
    reject([&] { run(header, 1, 1, 1016); });
    m.put(cx + 36, 0u);
    reject([&] { run(header, 1, 1); });
    m.put(header + 24, UINT64_MAX - 5);
    reject([&] { run(header, 1, 1); });
    reject([&] { payload(0); });
}
