#include "scoped_targets.hpp"
#include <string>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t packet = 0x123400010000, page = 0x4000, target = 0xfedcba9876543210;
constexpr std::string_view then_id = "xb8VgcXQhvI", else_id = "QmfvaYpsOcI", jump_id = "2BS4EtAaF28";
using Words = std::array<uint32_t, 16>;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("target patch check at " + std::to_string(line));
}

template<class T> T read_at(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void exercise(cpu::Engine& engine) {
    engine.map(packet, page, 6);
    auto put = [&](uint64_t address, auto value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto reject = [&](std::string_view nid, cpu::Registers args, std::string_view why) {
        using Page = std::array<uint8_t, page>;
        const auto before = read_at<Page>(engine, packet);
        try { scoped_targets(engine, nid, args); }
        catch (const std::runtime_error& error) {
            check(why == error.what() && read_at<Page>(engine, packet) == before);
            return;
        }
        throw std::runtime_error("invalid target patch accepted");
    };

    const cpu::Registers args{.rdi=packet, .rsi=target, .rdx=0xffff0000000fffff};
    Words branch{0xc00c3f00, 0x302, 2, 3, 4, 5, 6, 7, 8, 9, 0x1ab00123, 11, 12, 0x2ef00456, 14, 15};
    put(packet, branch);
    reject(then_id, args, "invalid_agc_patch_range");
    engine.protect_data(packet, page, 6);
    check(!scoped_targets(engine, then_id, args));
    branch[8] = 0x76543210;
    branch[9] = 0xfedcba98;
    branch[10] = 0x1abfffff;
    check(read_at<Words>(engine, packet) == branch);
    check(!scoped_targets(engine, else_id, {.rdi=packet, .rsi=0x1004, .rdx=0}));
    branch[11] = 0x1004;
    branch[12] = 0;
    branch[13] = 0x2ef00000;
    check(read_at<Words>(engine, packet) == branch);
    reject(jump_id, args, "invalid_agc_target_packet");
    for (auto id : {then_id, else_id, jump_id}) {
        const bool jump = id == jump_id;
        const uint32_t header = jump ? 0xc0023f00 : 0xc00c3f00;
        for (auto change : {1u, 0x100u, 0x10000u}) {
            put(packet, header ^ change);
            reject(id, args, "invalid_agc_target_packet");
        }
        put(packet, header);
        reject(id, {.rdi=packet, .rsi=0}, "invalid_agc_patch_target");
        reject(id, {.rdi=packet, .rsi=target + 2}, "invalid_agc_patch_target");
        reject(id, {.rdi=packet, .rsi=target, .rdx=0x100000}, "invalid_agc_patch_target");
        reject(id, {.rdi=packet + 1, .rsi=target}, "invalid_agc_patch_range");
        reject(id, {.rdi=UINT64_MAX - 3, .rsi=target}, "invalid_agc_patch_range");
        put(packet + page - 4, header);
        reject(id, {.rdi=packet + page - 4, .rsi=target}, "invalid_agc_patch_range");
        engine.protect_data(packet, page, 4);
        reject(id, args, "agc_patch_unwritable");
        engine.protect_data(packet, page, 6);
    }
    Words jump{0xc0023f00, 1, 2, 0x3bc00321, 4, 5};
    put(packet, jump);
    check(!scoped_targets(engine, jump_id, args));
    jump[1] = 0x76543210;
    jump[2] = 0xfedcba98;
    jump[3] = 0x3bcfffff;
    check(read_at<Words>(engine, packet) == jump);
    reject(else_id, args, "invalid_agc_target_packet");
    reject("unknown", args, "unsupported_scoped_targets");

    constexpr auto buffer = packet + 256, start = buffer + 56, end = start + 12;
    put(buffer, std::array<uint64_t, 7>{start, end, start, end});
    const cpu::Registers index{.rdi=buffer, .rsi=0x107, .rdx=0x106, .rcx=1};
    check(scoped_targets(engine, "GIIW2J37e70", index) == start);
    check(read_at<std::array<uint32_t, 3>>(engine, start) ==
          std::array<uint32_t, 3>{0xc0017a00, 0x20000243, 0x483});
    check(read_at<uint64_t>(engine, buffer + 16) == end);
    reject("GIIW2J37e70", index, "unsupported_agc_command_capacity");
}
}

int main() try {
    auto engine = cpu::unicorn();
    exercise(*engine);
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
