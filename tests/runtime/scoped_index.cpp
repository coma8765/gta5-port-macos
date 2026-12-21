#include <cstdio>
#include "scoped_index.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t page = 0x4000, dcb = 0x9000000000, cursor = dcb + 0x100;
constexpr uint64_t sp = 0x104000, upper = 0xdeadbeef00000000;
constexpr ScopedStackBounds stack{sp, sp + 16};
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) std::fprintf(stderr, "check failed at %d\n", line);
    if (!ok) throw std::runtime_error("scoped_index_test_failed");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->protect_data(dcb, page, 6);
    engine->map(sp, page, 6);
    auto store = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto snapshot = [&] {
        std::array<uint8_t, page> bytes{};
        engine->read(dcb, bytes);
        return bytes;
    };
    auto reset = [&](size_t capacity) {
        std::array<uint32_t, 17> fill{};
        fill.fill(0xcccccccc);
        store(cursor, fill);
        store(dcb, std::array<uint64_t, 7>{cursor, dcb + page, cursor, cursor + capacity * 4});
    };
    auto reject = [&](std::string_view nid, cpu::Registers args, std::string_view reason,
                      ScopedStackBounds bounds = stack) {
        const auto before = snapshot();
        try { scoped_index(*engine, nid, args, bounds); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid_scoped_index_accepted");
    };
    auto expect = [&](std::string_view nid, cpu::Registers args, std::initializer_list<uint32_t> words) {
        check(std::ranges::count(scoped_index_nids, nid) == 1);
        reset(words.size() - 1);
        reject(nid, args, "unsupported_agc_command_capacity");
        reset(words.size());
        auto expected = snapshot();
        auto write = [&](uint64_t address, auto value) {
            const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
            std::copy(bytes.begin(), bytes.end(), expected.begin() + (address - dcb));
        };
        uint64_t next = cursor;
        for (auto word : words) {
            write(next, word);
            next += 4;
        }
        write(dcb + 16, next);
        check(scoped_index(*engine, nid, args, stack) == cursor && snapshot() == expected);
    };

    // Identical ABI inputs encode either a byte offset or a full pointer.
    const cpu::Registers dispatch{.rdi=dcb, .rsi=0x1234567887654320, .rdx=UINT64_MAX};
    expect("CtB+A9-VxO0", dispatch, {0xc0011600, 0x87654320, 0xa079});
    expect("j3EtxFkSIhQ", dispatch, {0xc0021600, 0x87654320, 0x12345678, 0xa079});
    expect("8N2tmT3jmC8", {.rdi=dcb, .rsi=upper | 7}, {0xc0001300, 7});
    expect("l4fM9K-Lyks", {.rdi=dcb, .rsi=0x123456780003}, {0xc0012600, 0x56780002, 0x1234});
    expect("B+aG9DUnTKA", {.rdi=dcb, .rsi=upper | 5, .rdx=upper, .rcx=0x100},
           {0xc0033500, 1, 5, 0, 0x20});
    expect("q88lQ+GP5Yk", {.rdi=dcb, .rsi=upper | 7, .rdx=0x123456780003, .rcx=0x100000100},
           {0xc0042700, 7, 0x56780003, 0x1234, 7, 0});
    expect("Rlx+bykm0r0", {.rdi=dcb, .rsi=upper | 6, .rdx=0x123456780003,
                          .rcx=0x1122334455667788, .r8=upper, .r9=0x100},
           {0xc0017904, 0x342, 0xc6000006, 0xc0073a00, 6, 0x56780003, 0x1234, 1, 0x55667788, 0x11223344,
            0, 0xa0, 0xc0017904, 0x342, 0xc6000000});

    // Stage 3 and 5 use 0x10c. Disabled offsets encode the sentinel 0x280.
    expect("t1vNu082-jM", {.rdi=dcb, .rsi=upper | 8, .rdx=0x60280505},
           {0xc0032500, 8, 0x10e, 0x111, 0x20});
    expect("1q1titRBL6o", {.rdi=dcb, .rsi=upper | 4, .rdx=0x100000501},
           {0xc0032400, 4, 0x8e, 0x280, 2});

    cpu::Registers multi{.rsp=sp, .rdi=dcb, .rsi=upper | 12, .rdx=upper | 1, .rcx=upper | 3,
                         .r8=0x1234567887654320, .r9=upper | 20};
    store(sp + 8, uint64_t{0xa328051d});
    expect("ypVBz4uPKcQ", multi,
           {0xc0017904, 0x342, 0xc6000005, 0xc0083800, 12, 0x10e, 0x111, 0xc800010f, 3,
            0x87654320, 0x12345678, 20, 0x20, 0xc0017904, 0x342, 0xc6000000});
    reject("ypVBz4uPKcQ", multi, "invalid_scoped_dcb_stack", {sp, sp + 15});
    multi.r8 = 0;
    reject("ypVBz4uPKcQ", multi, "invalid_scoped_count_address");
    multi.r8 = 3;
    reject("kUlvghKs-mA", multi, "invalid_scoped_count_address");
    multi.rdx = upper;
    store(sp + 8, uint64_t{0x100000100});
    expect("kUlvghKs-mA", multi,
           {0xc0017904, 0x342, 0xc6000008, 0xc0082c00, 12, 0x280, 0x280, 0x280, 3,
            3, 0, 20, 2, 0xc0017904, 0x342, 0xc6000000});
    multi.rsp = sp + page;
    reject("kUlvghKs-mA", multi, "invalid_scoped_dcb_stack", {});
    multi.rsp = UINT64_MAX - 8;
    reject("ypVBz4uPKcQ", multi, "invalid_scoped_dcb_stack", {});
    reject("q88lQ+GP5Yk", {.rdi=dcb}, "invalid_scoped_index_address");
    reject("q88lQ+GP5Y", {.rdi=dcb}, "unsupported_scoped_index");
    return 0;
} catch (const std::exception& ex) {
    if (std::string_view(ex.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
}
