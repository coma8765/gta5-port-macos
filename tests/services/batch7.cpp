#include "services/scoped_media.hpp"
#include "services/agc_sizes.hpp"
#include <ctime>
#include <iostream>
#include <limits>

using namespace ps5;
using namespace ps5::services;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("batch7 line " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 32768> bytes{};
    uint64_t deny{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> b) override {
        if (!a || a > bytes.size() || b.size() > bytes.size() - a) return cpu::CopyResult::unmapped;
        std::memcpy(b.data(), bytes.data() + a, b.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> b) override {
        if (!a || a == deny || a > bytes.size() || b.size() > bytes.size() - a)
            return cpu::CopyResult::protected_access;
        std::memcpy(bytes.data() + a, b.data(), b.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t a, auto x) {
        check(write(a, {reinterpret_cast<uint8_t*>(&x), sizeof(x)}) == cpu::CopyResult::ok);
    }
    template <class T = uint64_t> T get(uint64_t a) {
        T x{};
        check(acm7::read(*this, a, x));
        return x;
    }
};
struct Test {
    Memory m;
    ScopedMedia media;
    using R = cpu::Registers;
    const R fft{.rsp = 64, .rdi = 128, .rsi = 256, .rdx = 1, .r8 = 160};
    const R start{.rdi = 1, .rsi = 1, .rdx = 208, .r8 = 224};
    const R wait{.rdi = 1, .rsi = 1};
    [[gnu::noinline]] uint64_t call(size_t n, R r) { return media.dispatch(media_acm_nids[n], m, r); }
    void fails(size_t i, R r, std::string_view why) {
        auto before = m.bytes;
        try {
            call(i, r);
        } catch (const std::runtime_error& e) {
            check(e.what() == why && before == m.bytes);
            return;
        }
        check(false);
    }
    Test() {
        m.put(72, 184ull);
        m.put(80, 1ull);
        m.put(128, acm7::Info{1024, 0, 2048});
        m.put(160, 4096ull);
        m.put(184, 8192ull);
        m.put(208, 128ull);
        m.put(4096, 1.0f);
        check(!call(2, {.rdi = 16}) && m.get<uint32_t>(16) == 1);
    }
    void run() {
        fails(1, wait, "acm_wait_without_batch");
        check(call(5, {.rsp = UINT64_MAX, .rdi = 128, .rsi = 256, .rdx = 1, .r8 = 160}) == acm7::bad);
        m.put(160, 4097ull);
        check(call(5, fft) == acm7::alignment);
        m.put(160, 4096ull);
        m.put(144, 71ull);
        check(call(5, fft) == acm7::full);
        m.put(144, 2048ull);
        m.deny = 128;
        auto before = m.bytes;
        check(call(5, fft) == acm7::bad && before == m.bytes);
        m.deny = 0;
        check(!call(5, fft) && m.get(136) == 72);
        check(m.get<std::array<uint64_t, 9>>(1024) ==
              std::array<uint64_t, 9>{0x39030700, 0xd0a, 0x200000006, 4096, 10, 0xa0a, 0x80a, 0x400000008, 8192});
        m.deny = 224;
        before = m.bytes;
        check(call(0, start) == acm7::bad && before == m.bytes);
        fails(1, wait, "acm_wait_without_batch");
        m.deny = 0;
        check(!call(0, start) && m.get<uint32_t>(224) == 1 && !call(1, wait));
        for (int i = 0; i < 256; ++i)
            check(m.get<float>(8192 + 4 * i) == float(i == 1 || !(i & 1)));
        m.put(4096, 0.0f);
        m.put(4100, 1.0f);
        check(!call(0, start) && m.get<uint32_t>(224) == 2);
        check(m.get<float>(8196) == -1 && std::abs(m.get<float>(8204) + 0.02454123f) < 0.000001f);
        m.put(136, 80ull);
        m.put(1096, 0xdeadull);
        fails(0, start, "unsupported_acm_command");
        fails(1, {.rdi = 1, .rsi = 3}, "acm_wait_without_batch");
        check(!call(3, {.rdi = 1}) && call(1, wait) == 0x81940002);
        check(!call(2, {.rdi = 16}) && m.get<uint32_t>(16) == 2);
        fails(1, {.rdi = 2, .rsi = 1}, "acm_wait_without_batch");
        media.reset(0x10b);
        check(call(1, {.rdi = 2, .rsi = 1}) == 0x81940002);
    }
    void compare_fft() {
        check(!call(5, fft));
        // Decode the same command with a second empty descriptor to
        // exercise the general batch path. Compare every packed component.
        m.put(216, 320ull);
        auto multi = start;
        multi.rsi = 2;
        uint32_t seed = 7;
        for (unsigned j = 0; j < 36; ++j) {
            for (unsigned i = 0; i < 128; ++i) {
                seed = seed * 1664525u + 1013904223u;
                float sample = float(int32_t(seed)) * 0x1p-31f;
                if (j == 0) sample = 1;
                if (j == 1) sample = i % 2 ? 1 : -1;
                if (j == 2 && i == 45) sample = std::numeric_limits<float>::infinity();
                if (j == 3 && i == 0) sample = std::numeric_limits<float>::quiet_NaN();
                m.put(4096 + i * 4, sample);
            }
            check(!call(0, start));
            const auto fast = m.get<std::array<float, 256>>(8192);
            check(!call(0, multi));
            const auto reference = m.get<std::array<float, 256>>(8192);
            for (size_t i = 0; i < fast.size(); ++i) {
                if (std::isnan(reference[i]))
                    check(std::isnan(fast[i]));
                else
                    check(fast[i] == reference[i] || std::abs(fast[i] - reference[i]) < 1e-6f);
            }
        }
        auto alias = start;
        alias.r8 = 8192 + 1023;
        fails(0, alias, "unsupported_acm_output_alias");
        alias.r8 = 8192 - 3;
        fails(0, alias, "unsupported_acm_output_alias");
        m.deny = 8192;
        auto before = m.bytes;
        check(call(0, start) == acm7::bad && before == m.bytes);
        m.deny = 0;
        check(!call(0, start) && m.get<uint32_t>(224) == 73);
        m.put(1024, m.get(1024) ^ (1ull << 33));
        fails(0, start, "invalid_acm_transform_header");
    }
    void split() {
        auto f = fft;
        f.r9 = f.rcx = 1;
        m.put(80, 5ull);
        m.put(192, 12288ull);
        m.put(4096, uint32_t{0x3c00});
        check(!call(5, f) && m.get(136) == 80);
        check(!call(0, start) && !call(1, wait));
        check(m.get<uint16_t>(8192) == 0x3c00 && m.get<uint16_t>(12288) == 0x3c00);
        m.put(136, 0ull);
        f.rsi = 2048;
        check(!call(5, f) && !call(0, start));
        check(m.get<uint16_t>(12288) == 0x3c00);
    }
    void reverb() {
        const R r{.rsp = 64, .rdi = 128, .rsi = 1, .rdx = 256, .rcx = 1, .r8 = 320};
        m.put(72, 328ull);
        m.put(256, std::array<uint64_t, 6>{0x200000080, 1, 0, 336, 344, 0});
        m.put(320, std::array<uint64_t, 4>{384, 416, 464, 4096});
        m.put(384, std::array<uint64_t, 4>{0x200000080, 1, 0, 480});
        m.put(416, std::array<uint64_t, 5>{0x100000080, 488, 496, 0, 0});
        m.put(464, std::array<uint64_t, 2>{8192, 0});
        m.put(480, std::array<uint64_t, 3>{512, 16384, 20480});
        m.put(512, std::array<uint64_t, 2>{12288, 0});
        m.deny = 128;
        auto before = m.bytes;
        check(call(4, r) == acm7::bad && before == m.bytes);
        m.deny = 0;
        check(!call(4, r) && m.get(136) == 120 && m.get(144) == 1408);
        check(m.get(272) == 0x100000001 && m.get(1088) == 9216 && m.get(1096) == 0x8000000000000b00);
        check(m.get(2432) == 8192 && m.get(2440) == 12288 && m.get(2944) == 16384);
        fails(0, start, "unsupported_acm_command");
    }
};
#ifdef BATCH7_TIMING
[[gnu::noinline]] uint32_t query(size_t i, unsigned n) {
    return agc_size(i, {.rdi = n});
}
void bench(int symbol, unsigned count, auto f) {
    uint64_t sum = 0;
    auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned i = 0; i < count; ++i)
        sum += f(i);
    auto end = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    std::cout << symbol << " " << double(end - start) / count << " " << count << " " << sum << "\n";
}
#endif
} // namespace
int main() {
    Test{}.run();
    Test{}.split();
    Test{}.reverb();
#ifdef BATCH7_TIMING
    Test t;
    bench(149, 50000, [&](unsigned) {
        t.m.put(136, 0ull);
        return t.call(5, t.fft);
    });
    bench(181, 2000, [&](unsigned) { return t.call(0, t.start); });
    bench(152, 200000, [&](unsigned) { return t.call(1, t.wait); });
    for (size_t i = 0; i < agc_sizes.size(); ++i)
        if (agc_sizes[i].nid == "t7PlZ9nt5Lc" || agc_sizes[i].nid == "hL7C0IRpWZI")
            bench(agc_sizes[i].nid == "t7PlZ9nt5Lc" ? 688 : 689, 200000,
                  [&](unsigned j) { return query(i, j % 64); });
#endif
    Test{}.compare_fft();
}
