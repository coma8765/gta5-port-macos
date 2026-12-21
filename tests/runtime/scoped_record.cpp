#include "scoped_record.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t map_size = 0x4000, dcb = 0x9000000000, cursor = dcb + 0x100;
constexpr uint64_t upper = 0xdeadbeef00000000;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_record_test_failed");
}

struct Site { uint64_t offset; std::string_view nid; };
constexpr Site sites[]{
    {154, "TRO721eVt4g"},
    {158, "ZvwO9euwYzc"}, {160, "vcmNN+AAXnY"}, {162, "d-6uF9sZDIU"},
    {164, "-HOOCn0JY48"}, {166, "Qrj4c+61z4A"}, {168, "z2duB-hHQSM"},
    {172, "hvUfkUIQcOE"}, {174, "6lNcCp+fxi4"}, {176, "vRoArM9zaIk"},
    {220, "k3GhuSNmBLU"}, {222, "Yw0jKSqop+E"}
};
}

int main() try {
    std::array<RecordOperation, std::size(sites)> ops{};
    for (size_t i = 0; i < ops.size(); ++i) {
        const auto [offset, nid] = sites[i];
        ops[i] = scoped_record_operation(user_trap + offset, nid);
        check(ops[i] && !scoped_record_operation(user_trap + offset + 1, nid));
        check(!scoped_record_operation(user_trap + offset, nid.substr(0, 10)));
        for (const auto& other : sites)
            if (other.offset != offset) check(!scoped_record_operation(user_trap + offset, other.nid));
    }

    auto engine = cpu::unicorn();
    engine->map(dcb, map_size, 6);
    engine->protect_data(dcb, map_size, 6);
    auto store = [&](uint64_t address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    auto reset = [&](size_t capacity = 64) {
        std::array<uint32_t, 65> prior{};
        prior.fill(0xcccccccc);
        store(cursor, prior);
        store(dcb, std::array<uint64_t, 7>{cursor, dcb + map_size, cursor, cursor + capacity * 4});
    };
    auto snapshot = [&] {
        std::array<uint8_t, map_size> bytes{};
        engine->read(dcb, bytes);
        return bytes;
    };
    auto expect = [&](RecordOperation op, cpu::Registers args, std::initializer_list<uint32_t> words) {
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
        check(op(*engine, args) == cursor && snapshot() == expected);
    };
    auto reject = [&](RecordOperation op, cpu::Registers args, std::string_view reason) {
        const auto before = snapshot();
        try { op(*engine, args); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid scoped record accepted");
    };

    reset();
    expect(ops[0], {.rdi=dcb, .rsi=upper | 0xfff, .rdx=upper | 15}, {0xc0001200, 15});
    reject(ops[0], {.rdi=dcb, .rsi=0x1000}, "unsupported_agc_reset_queue");
    reject(ops[0], {.rdi=dcb, .rdx=16}, "unsupported_agc_reset_queue");

    // Command/src/Packet.cpp WriteIndirectRegisters and PatchIndirect*.
    // The encoded table need not be mapped at record time.
    constexpr uint32_t headers[]{0xc0039f00, 0xc0036300, 0xc0036400};
    for (size_t bank = 0; bank < 3; ++bank) {
        const auto i = 1 + bank * 3;
        const auto header = headers[bank];
        reset(5);
        expect(ops[i], {.rdi=dcb, .rsi=0x123456780003, .rdx=upper | 0x4002},
               {header, 0x56780000, 0x1234, 0x80000000, 2});
        reject(ops[i+1], {.rdi=cursor, .rsi=0x1001}, "unsupported_agc_indirect_address");
        reject(ops[2 + ((bank + 1) % 3) * 3], {.rdi=cursor, .rsi=0x1000}, "invalid_agc_indirect_packet");
        check(!ops[i+1](*engine, {.rdi=cursor, .rsi=0xabcd98760004}));
        check(!ops[i+2](*engine, {.rdi=cursor, .rsi=upper | 0x3ffd}));
        std::array<uint8_t, 20> packet{};
        engine->read(cursor, packet);
        check(std::bit_cast<std::array<uint32_t, 5>>(packet) ==
              std::array<uint32_t, 5>{header, 0x98760004, 0xabcd, 0x80000000, 0x3fff});
        reject(ops[i+2], {.rdi=cursor, .rsi=1}, "unsupported_agc_indirect_count");
        reject(ops[i], {.rdi=dcb, .rdx=1}, "unsupported_agc_indirect_address");
        reset(4);
        reject(ops[i], {.rdi=dcb}, "unsupported_agc_command_capacity");
    }

    // AnyPS5 7251c7a8 DcbState/src/ContextState.cpp, including op 1's
    // dedicated public entry and the grouped NOPs used by the other ops.
    reset(5);
    expect(scoped_context_state, {.rdi=dcb}, {0xc0031068, 0, 0, 0, 0});
    reset(5);
    expect(scoped_context_state, {.rdi=dcb, .rsi=1}, {0xc0012800, 0, 0x80018001, 0xc0001200, 1});
    reset(27);
    expect(scoped_context_state, {.rdi=dcb, .rsi=upper | 2},
           {0xc0011068, 2, 0, 0xc0031000, 0, 0, 0, 0,
            0xc0061000, 0, 0, 0, 0, 0, 0, 0,
            0xc0071000, 0, 0, 0, 0, 0, 0, 0, 0, 0xc0001000, 0});
    reset(32);
    expect(scoped_context_state, {.rdi=dcb, .rsi=3},
           {0xc0031068, 3, 0, 0, 0, 0xc0061000, 0, 0, 0, 0, 0, 0, 0,
            0xc0071000, 0, 0, 0, 0, 0, 0, 0, 0,
            0xc0011000, 0, 0, 0xc0001000, 0, 0xc0031000, 0, 0, 0, 0});
    reset(31);
    reject(scoped_context_state, {.rdi=dcb, .rsi=3}, "unsupported_agc_command_capacity");
    reject(scoped_context_state, {.rdi=dcb, .rsi=4}, "invalid_agc_context_operation");

    // WriteRegisters(snapshotAll=true) must preserve later pairs even
    // when the first packet would overwrite part of its own input.
    constexpr std::array<uint32_t, 12> pairs{
        0xabcd0008, 11, 9, 12, 0xfffe, 21, 0xffff, 22, 0, 31, 0, 41};
    const cpu::Registers sh{.rdi=dcb, .rsi=cursor, .rdx=upper | 6};
    reset(14);
    store(cursor, pairs);
    expect(scoped_sh_pairs, sh, {0xc0027600, 8, 11, 12, 0xc0027600, 0xfffe, 21, 22,
                                 0xc0017600, 0, 31, 0xc0017600, 0, 41});
    reset(13);
    store(cursor, pairs);
    reject(scoped_sh_pairs, sh, "unsupported_agc_command_capacity");
    expect(scoped_sh_pairs, {.rdi=dcb, .rdx=upper}, {});
    reject(scoped_sh_pairs, {.rdi=dcb, .rdx=1}, "invalid_agc_register_list");
    reject(scoped_sh_pairs, {.rdi=dcb, .rsi=cursor, .rdx=0x4000}, "invalid_agc_register_list");
    reject(scoped_sh_pairs, {.rdi=dcb, .rsi=dcb+map_size-4, .rdx=1}, "unreadable_agc_register_list");

    reset(5);
    expect(ops[10], {.rdi=dcb, .rsi=upper | 7, .rdx=upper | 8, .rcx=upper | 9, .r8=UINT64_MAX},
           {0xc0031500, 7, 8, 9, 0xa079});
    reset(5);
    expect(ops[10], {.rdi=dcb}, {0xc0031500, 0, 0, 0, 0x41});
    reset(2);
    expect(scoped_instances, {.rdi=dcb, .rsi=upper | 17}, {0xc0002f00, 17});
    reset(3);
    expect(ops[11], {.rdi=dcb, .rsi=upper | 120, .rdx=0x100}, {0xc0012d00, 120, 0x22});
    reset(3);
    expect(ops[11], {.rdi=dcb, .rsi=6, .rdx=0x100000100}, {0xc0012d00, 6, 2});
    reset(1);
    for (auto op : {ops[10], ops[11], scoped_instances})
        reject(op, {.rdi=dcb, .rsi=1}, "unsupported_agc_command_capacity");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
