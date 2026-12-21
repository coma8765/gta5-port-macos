#include "scoped_info.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x9000000000, page = 0x4000, cmd = base + 0x100;
constexpr uint64_t upper = 0xdeadbeef00000000;
constexpr std::array<std::string_view, 9> ids{
    "w6Dj1VJt5qY", "K2mciNVxUCE", "n8vgpaQg6dA", "-DtvmQ-tgEA", "dolOmWH+huQ",
    "Lkf86B98qPc", "MlEw1feXcjg", "J8YCgfKAMQs", "T9fjQIINoeE"};
static_assert(ids == scoped_info_nids);
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_info_test_failed");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, 2 * page, 6);
    engine->protect_data(base, 2 * page, 6);
    auto store = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto read = [&]<typename T>(uint64_t address, T) {
        std::array<uint8_t, sizeof(T)> bytes{};
        engine->read(address, bytes);
        return std::bit_cast<T>(bytes);
    };
    auto call = [&](size_t i, cpu::Registers args) {
        return scoped_info(*engine, ids[i], args, {});
    };
    auto reject = [&](size_t i, cpu::Registers args, std::string_view reason) {
        using Snapshot = std::array<uint8_t, 2 * page>;
        const auto before = read(base, Snapshot{});
        try { call(i, args); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && before == read(base, Snapshot{}));
            return;
        }
        throw std::runtime_error("invalid scoped info accepted");
    };
    check(!call(3, {.rdi=upper}));
    reject(3, {.rdi=1}, "unsupported_agc_submit_mode");
    store(base, std::array<uint64_t, 7>{cmd, base + page, cmd, cmd + 20});
    store(cmd, std::array<uint64_t, 3>{UINT64_MAX, UINT64_MAX, UINT64_MAX});
    check(call(1, {.rdi=base, .rsi=upper | 1}) == cmd);
    check(call(1, {.rdi=base, .rsi=4}) == cmd + 4);
    check(read(base + 16, uint64_t{}) == cmd + 20);
    check(read(cmd, std::array<uint32_t, 6>{}) ==
          std::array<uint32_t, 6>{0xffff1000, 0xc0021000, 0, 0, 0, UINT32_MAX});
    reject(1, {.rdi=base, .rsi=2}, "unsupported_agc_command_capacity");
    check(call(5, {.rdi=cmd}) == 1 && call(5, {.rdi=cmd+4}) == 4);
    check(!call(0, {.rdi=cmd, .rsi=upper | 1}));
    check(read(cmd, 0u) == 0xffff1001 && call(5, {.rdi=cmd}) == 1);
    reject(0, {.rdi=cmd, .rsi=2}, "invalid_agc_predication");
    reject(5, {.rdi=cmd+1}, "invalid_agc_patch_range");

    using Range = std::array<uint32_t, 7>;
    const Range original{0x80000000, 0xffff1000, 0xc0012d00, 0x123, 2, 0xc0004600, 0x407};
    store(cmd, original);
    reject(5, {.rdi=cmd}, "invalid_agc_packet_type");
    reject(2, {.rdi=cmd, .rsi=cmd+24, .rdx=1}, "invalid_agc_predication_range");
    reject(2, {.rdi=cmd, .rsi=cmd+28, .rdx=2}, "invalid_agc_predication_range");
    check(!call(2, {.rdi=cmd, .rsi=cmd+28, .rdx=upper | 1}));
    check(read(cmd, Range{}) == Range{0x80000000, 0xffff1000, 0xc0012d01, 0x123, 2, 0xc0004601, 0x407});
    check(!call(2, {.rdi=cmd, .rsi=cmd+28}) && read(cmd, Range{}) == original);
    constexpr auto split = base + page;
    store(split - 8, std::array<uint32_t, 4>{0xc0004600, 7, 0xc0004600, 8});
    engine->protect_data(split, page, 4);
    reject(2, {.rdi=split-8, .rsi=split+8, .rdx=1}, "agc_patch_unwritable");

    constexpr auto front = base + 0x400, back = base + 0x500;
    constexpr cpu::Registers query{.rdi=cmd, .rsi=front, .rdx=back};
    using Answer = std::array<uint32_t, 4>;
    store(cmd, Answer{1, 2, 3, 0xbeefcafe});
    for (uint8_t type : {4, 5}) {
        store(front + 90, type);
        store(back + 90, uint8_t(type + 2));
        store(back + 92, uint8_t(13));
        check(!call(4, query) && read(cmd, Answer{}) == Answer{104, 0, 4, 0xbeefcafe});
        store(back + 90, uint8_t(type == 4 ? 7 : 6));
        check(call(4, query) == 0x8a6c0008u && read(cmd, Answer{}) == Answer{104, 0, 4, 0xbeefcafe});
    }
    reject(4, {.rdi=cmd, .rsi=front, .rdx=split+page-95}, "invalid_agc_shader_half");

    using Release = std::array<uint32_t, 8>;
    Release packet{0xc0064900, 0x06000528, 0x40000000, 4, 8, 0, 0, 99};
    store(cmd, packet);
    check(!call(6, {.rdi=cmd, .rsi=0x1122334455667788}));
    packet[5] = 0x55667788;
    packet[6] = 0x11223344;
    check(read(cmd, Release{}) == packet);
    check(!call(7, {.rdi=cmd, .rsi=0xffff0101}));
    packet[1] = 0x06301528;
    check(read(cmd, Release{}) == packet);
    check(!call(8, {.rdi=cmd, .rsi=0xff2f}));
    packet[1] = 0x0630162f;
    check(read(cmd, Release{}) == packet);
    check(!call(8, {.rdi=cmd, .rsi=0x2e}));
    packet[1] = 0x0630152e;
    check(read(cmd, Release{}) == packet);
    reject(7, {.rdi=cmd, .rsi=0x1000}, "invalid_agc_release_gcr");
    reject(8, {.rdi=cmd, .rsi=0x40}, "invalid_agc_release_action");
    packet[2] = 0x20000000;
    store(cmd, packet);
    reject(6, {.rdi=cmd, .rsi=1ull<<32}, "invalid_agc_release_data");
    packet[2] = 0xa0000000;
    store(cmd, packet);
    reject(6, {.rdi=cmd, .rsi=1}, "invalid_agc_release_data");
    check(!call(6, {.rdi=cmd}) && read(cmd, Release{}) == packet);
    packet[2] = 0x04000000;
    store(cmd, packet);
    reject(6, {.rdi=cmd}, "invalid_agc_release_data");
    packet[3] = packet[4] = 0;
    store(cmd, packet);
    reject(6, {.rdi=cmd, .rsi=1}, "invalid_agc_release_data");
    check(!call(6, {.rdi=cmd}));
    packet[5] = packet[6] = 0;
    check(read(cmd, Release{}) == packet);
    store(cmd, 0xc0044700u);
    for (auto i : {6, 7, 8}) reject(i, {.rdi=cmd}, "invalid_agc_release_packet");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
