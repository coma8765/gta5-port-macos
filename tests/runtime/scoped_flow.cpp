#include <cstdio>
#include "scoped_flow.hpp"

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
constexpr ScopedStackBounds stack{sp, sp + 52};
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) std::fprintf(stderr, "check failed at %d\n", line);
    if (!ok) throw std::runtime_error("scoped_flow_test_failed");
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
        try { scoped_flow(*engine, nid, args, bounds); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid_scoped_flow_accepted");
    };
    auto expect = [&](std::string_view nid, cpu::Registers args, std::initializer_list<uint32_t> words) {
        check(std::ranges::count(scoped_flow_nids, nid) == 1);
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
        check(scoped_flow(*engine, nid, args, stack) == cursor && snapshot() == expected);
    };

    auto patch = [&](std::string_view nid, uint64_t value, size_t offset,
                     std::initializer_list<uint32_t> words) {
        check(std::ranges::count(scoped_flow_nids, nid) == 1);
        auto expected = snapshot();
        for (auto word : words) {
            const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(word);
            std::copy(bytes.begin(), bytes.end(), expected.begin() + (cursor - dcb + offset * 4));
            ++offset;
        }
        check(!scoped_flow(*engine, nid, {.rdi=cursor, .rsi=value}, stack) && snapshot() == expected);
    };
    expect("xSAR0LTcRKM", {.rdi=dcb, .rsi=2, .rdx=6, .rcx=0x1234567887654323, .r8=0x12345678},
           {0xc0023f00, 0x87654320, 0x12345678, 0x2f245678});
    expect("e1DFTg+Sd8U", {.rdi=dcb, .rsi=7, .rdx=0x123456780003, .rcx=upper | 12},
           {0xc0023f00, 0x56780000, 0x1234, 0x3f90000c});
    reject("GXBlM-ekzrI", {.rdi=cursor, .rsi=8}, "invalid_scoped_branch_patch");

    const cpu::Registers branch{.rsp=sp, .rdi=dcb, .rsi=7, .rdx=13, .rcx=0x1234567887654327,
                                .r8=0x1234567890abcdef, .r9=0xfedcba9876543210};
    store(sp + 8, std::array<uint64_t, 6>{0xffffff02, 0x1234567887654320, upper | 0xfffff,
                                           0x123401, 0x9999000012340000, upper | 13});
    expect("w1KFAHVqpaU", branch, {0xc00c3f00, 0x503, 0x87654320, 0x12345678, 0x90abcdef,
           0x12345678, 0x76543210, 0xfedcba98, 0x87654320, 0x12345678, 0x200fffff,
           0x12340000, 0x99990000, 0x1000000d});
    patch("GXBlM-ekzrI", 0x1000000008, 2, {8, 0x10});
    for (auto target : {0u, 4u})
        reject("GXBlM-ekzrI", {.rdi=cursor, .rsi=target}, "invalid_scoped_branch_patch");
    reject("w1KFAHVqpaU", branch, "invalid_scoped_dcb_stack", {sp, sp + 51});
    store(sp + 48, 0x100000u);
    reject("w1KFAHVqpaU", branch, "invalid_scoped_branch_target");
    store(sp + 48, 1u);
    store(sp + 40, uint64_t{0});
    reject("w1KFAHVqpaU", branch, "invalid_scoped_branch_target");
    store(sp + 48, 0u);
    store(sp + 16, uint64_t{5});
    reject("w1KFAHVqpaU", branch, "invalid_scoped_branch_target");
    store(sp + 16, uint64_t{8});
    store(sp + 8, 4u);
    reject("w1KFAHVqpaU", branch, "invalid_scoped_branch_target");

    cpu::Registers write{.rsp=sp, .rdi=dcb, .rsi=14, .rdx=7, .rcx=0x1234567887654321,
                         .r8=upper | 9, .r9=0xffff12345678};
    store(sp + 8, std::array<uint64_t, 2>{upper | 0x76543210, upper | 0xaaaaaaaa});
    expect("7toV+elXqNM", write, {0xc0074500, 0x316, 0x12345678, 0xffff, 0x76543210,
                                0xaaaaaaaa, 0x87654321, 0x12345678, 9});
    reject("7toV+elXqNM", write, "invalid_scoped_dcb_stack", {sp, sp + 19});
    write.r9 = 1ull << 48;
    reject("7toV+elXqNM", write, "invalid_scoped_poll_address");

    for (auto nid : {"BIPexNBSGog", "qyM2bxYFPAk"}) {
        expect(nid, {.rdi=dcb, .rsi=0x1234567887654323, .rdx=upper | 0x4007},
               {0xc0032200, 0x87654320, 0x12345678, 0, 7});
        reject(nid, {.rdi=dcb}, "invalid_scoped_cond_exec_address");
    }
    store(cursor + 4, 0x1234567au);
    store(cursor + 16, 0xfedcc123u);
    patch("3ZWa3AoyWZQ", 0xabcd00000007, 1, {6, 0xabcd});
    patch("YWTKOju587o", 0x123456780000, 1, {0x56780002, 0x1234});
    patch("k-JpyR2dYAM", cursor + 35, 4, {0xfedcc003});
    patch("ORWsxIbk4TE", cursor - 4, 4, {0xfedcfffa});
    reject("ziVA3whp3p4", {.rdi=cursor, .rsi=1}, "invalid_scoped_rewind_patch");

    for (auto nid : {"zfcxg-ewMK8", "DwICrVxerkY"})
        expect(nid, {.rdi=dcb, .rsi=upper | 3}, {0xc0005900, 0x80000000});
    patch("eWaWyFegzgQ", 0xff00, 1, {0});
    patch("ziVA3whp3p4", 0xff01, 1, {0x80000000});
    reject("eWaWyFegzgQ", {.rdi=cursor, .rsi=2}, "invalid_scoped_rewind_patch");
    reject("unknown", {.rdi=dcb}, "unsupported_scoped_flow");

    // A truncated packet or invalid opcode returns the guest status untouched.
    store(dcb + page - 16, 0xc0032200u);
    for (auto nid : {"3ZWa3AoyWZQ", "YWTKOju587o", "k-JpyR2dYAM", "ORWsxIbk4TE"}) {
        for (auto cmd : {cursor, dcb + page - 16, uint64_t{0}}) {
            const auto before = snapshot();
            check(scoped_flow(*engine, nid, {.rdi=cmd, .rsi=8}, stack) == 0x8a6c000c &&
                  snapshot() == before);
        }
    }
    return 0;
} catch (const std::exception& ex) {
    if (std::string_view(ex.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
}
