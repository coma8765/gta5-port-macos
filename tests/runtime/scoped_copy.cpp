#include "scoped_copy.hpp"
#include <string>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x100000, page = 0x4000, rsp = base + 128;
constexpr uint64_t buffer = base + 456, start = base + 512;
using Page = std::array<uint8_t, page>;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped copy check at " + std::to_string(line));
}

template<class T> T read_at(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void packets(cpu::Engine& engine, ScopedStackBounds stack) {
    auto store = [&](uint64_t address, auto value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    uint64_t cursor = start;
    const auto top = stack.top ? start + 0x400 : base + page;
    store(buffer, std::array<uint64_t, 7>{start, top, start, top, stack.top ? base : 0});
    auto expect = [&](std::string_view nid, cpu::Registers args, auto words) {
        check(scoped_copy(engine, nid, args, stack) == cursor);
        check(read_at<decltype(words)>(engine, cursor) == words);
        cursor += sizeof(words);
        check(read_at<uint64_t>(engine, buffer + 16) == cursor);
    };
    auto reject = [&](std::string_view nid, cpu::Registers args, std::string_view reason) {
        const auto before = read_at<Page>(engine, base);
        try { scoped_copy(engine, nid, args, stack); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && read_at<Page>(engine, base) == before);
            return;
        }
        throw std::runtime_error("invalid_scoped_copy_accepted");
    };

    cpu::Registers copy{.rsp=rsp, .rdi=buffer, .rsi=0x102, .rdx=5, .rcx=0x123456789ab0,
                        .r8=0x105, .r9=6};
    store(rsp + 8, std::array<uint64_t, 3>{0xdeadbeef00000010, 0x103, 0x103});
    expect("1rZSWUv1IRc", copy, std::array<uint32_t, 6>{
        0xc0044000, 0x42114102, 0x10, 0xdeadbeef, 0x56789ab0, 0x1234});
    expect("qzMN2XKGA4k", copy, std::array<uint32_t, 6>{
        0xc0044000, 0x02114205, 0x10, 0xdeadbeef, 0x56789ab0, 0x1234});
    store(rsp + 16, uint64_t{2});
    copy.r8 = 10;
    reject("1rZSWUv1IRc", copy, "invalid_scoped_copy_immediate");
    copy.r8 = 5;
    expect("qzMN2XKGA4k", copy, std::array<uint32_t, 6>{
        0xc0044000, 0x02104205, 0x10, 0xdeadbeef, 0x56789ab0, 0x1234});
    copy.rsp = base + page - 24;
    reject("qzMN2XKGA4k", copy, "invalid_scoped_dcb_stack");
    copy.rsp = UINT64_MAX - 16;
    reject("1rZSWUv1IRc", copy, "invalid_scoped_dcb_stack");

    cpu::Registers marker{.rsp=rsp, .rdi=buffer, .rsi=0, .rdx=0xaabbccdd};
    expect("u2T2DiA5hRI", marker, std::array<uint32_t, 2>{0xc0004200, 0});
    expect("+kSrjIVxKFE", marker, std::array<uint32_t, 2>{0xc000102c, 0});
    expect("H7uZqCoNuWk", marker, std::array<uint32_t, 3>{0xc0017904, 0x342, 0xc2000000});
    expect("6mFxkVqdmbQ", marker, std::array<uint32_t, 3>{0xc0017900, 0x342, 0xc2000000});
    marker.rsi = cursor; // Snapshot before the header overwrites the text.
    store(cursor, std::array<uint8_t, 5>{'a', 'b', 'c', 'd', 0});
    expect("cpCILPya5Zk", marker, std::array<uint32_t, 3>{0xc001102c, 0x64636261, 0});
    marker.rsi = base + page - 3;
    store(marker.rsi, std::array<uint8_t, 3>{0xfa, 0x81, 0});
    for (auto nid : {"QhCbS4X9Rl8", "xAeBOa0A3kk"})
        expect(nid, marker, std::array<uint32_t, 4>{0xc000102c, 0x81fa, 0xc0001030, 0});
    reject("unknown_nid", marker, "unsupported_scoped_copy");
    store(base + page - 1, uint8_t{1});
    reject("+kSrjIVxKFE", marker, "invalid_scoped_marker_text");
    marker.rsi = UINT64_MAX;
    reject("cpCILPya5Zk", marker, "invalid_scoped_marker_text");
    marker.rsi = 0;
    store(buffer + 16, top - 8);
    for (auto nid : {"QhCbS4X9Rl8", "xAeBOa0A3kk"})
        reject(nid, marker, stack.top ? "invalid_agc_scratch_cursor" : "unsupported_agc_command_capacity");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, page, 6);
    packets(*engine, {base, base + page});
    engine->protect_data(base, page, 6);
    packets(*engine, {});
    constexpr uint64_t text = base + 2 * page;
    engine->map(text, 4 * page, 6);
    const std::vector<uint8_t> unterminated(0x10000, 'm');
    engine->write(text, unterminated);
    const auto before = read_at<Page>(*engine, base);
    bool rejected = false;
    try { scoped_copy(*engine, "+kSrjIVxKFE", {.rdi=buffer, .rsi=text}); }
    catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "scoped_marker_too_long";
    }
    check(rejected && read_at<Page>(*engine, base) == before);
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
