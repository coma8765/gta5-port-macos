#include "scoped_record.hpp"
#include "scoped_event_op.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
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

    // Packet.cpp Reserve/Allocate: start empty and replace storage at each
    // growth boundary. The returned pointer still names the first packet.
    using Descriptor = std::array<uint64_t, 7>;
    constexpr uint64_t target = 0x800300, user = upper | 0x1234;
    auto split = [&](uint32_t op, std::initializer_list<std::initializer_list<uint32_t>> groups) {
        ScopedContextOp state;
        state.begin({.rdi=dcb, .rsi=upper | op});
        uint32_t reserved = 2;
        store(dcb, Descriptor{0, 0, 0, 0, target, user, upper | reserved});
        const auto empty = snapshot();
        check(!state.advance(*engine, false) && snapshot() == empty);
        auto start = cursor;
        auto remaining = groups.size();
        for (auto group : groups) {
            check(state.dcb == dcb && state.callback == target && state.user == user);
            check(state.requested == group.size() + reserved);
            ++reserved;
            const auto next = start + 4 * group.size();
            const auto limit = next + 4 * reserved;
            store(dcb, Descriptor{start, limit, start, 0, target, user, upper | reserved});
            auto expected = snapshot();
            std::memcpy(expected.data() + 16, &next, sizeof(next));
            std::memcpy(expected.data() + (start - dcb), group.begin(), 4 * group.size());
            const auto result = state.advance(*engine, true);
            check(result == (--remaining ? 0 : cursor));
            check(snapshot() == expected);
            start += 0x100;
        }
    };
    split(0, {{0xc0031068, 0, 0, 0, 0}});
    split(1, {{0xc0012800, 0, 0x80018001, 0xc0001200, 1}});
    split(2, {{0xc0011068, 2, 0},
              {0xc0031000, 0, 0, 0, 0, 0xc0061000, 0, 0, 0, 0, 0, 0, 0,
               0xc0071000, 0, 0, 0, 0, 0, 0, 0, 0},
              {0xc0001000, 0}});
    split(3, {{0xc0031068, 3, 0, 0, 0, 0xc0061000, 0, 0, 0, 0, 0, 0, 0,
               0xc0071000, 0, 0, 0, 0, 0, 0, 0, 0},
              {0xc0011000, 0, 0}, {0xc0001000, 0}, {0xc0031000, 0, 0, 0, 0}});

    auto fail_advance = [&](ScopedContextOp& state, bool resumed, std::string_view reason) {
        const auto before = snapshot();
        try { (void)state.advance(*engine, resumed); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid context growth accepted");
    };
    // With 24 usable words op2 publishes its first three, then needs
    // Reserve(22). A callback that leaves 21 cannot be retried indefinitely.
    reset(27);
    store(dcb + 32, std::array<uint64_t, 3>{target, user, 3});
    ScopedContextOp partial;
    partial.begin({.rdi=dcb, .rsi=2});
    check(!partial.advance(*engine, false) && partial.requested == 25);
    std::array<uint8_t, 16> prefix{};
    engine->read(cursor, prefix);
    check(std::bit_cast<std::array<uint32_t, 4>>(prefix) ==
          std::array<uint32_t, 4>{0xc0011068, 2, 0, 0xcccccccc});
    fail_advance(partial, false, "invalid_agc_context_resume");
    fail_advance(partial, true, "insufficient_agc_growth");

    reset(32);
    ScopedContextOp local;
    local.begin({.rdi=dcb, .rsi=3});
    fail_advance(local, true, "invalid_agc_context_resume");
    check(local.advance(*engine, false) == cursor && !local.requested);
    fail_advance(local, false, "invalid_agc_context_resume");
    local.begin({.rdi=dcb + map_size - 48});
    fail_advance(local, false, "invalid_agc_command_buffer");

    auto bad_descriptor = [&](Descriptor descriptor, std::string_view reason) {
        store(dcb, descriptor);
        ScopedContextOp state;
        state.begin({.rdi=dcb, .rsi=1});
        fail_advance(state, false, reason);
    };
    bad_descriptor({cursor, cursor + 16, cursor, 0}, "unsupported_agc_command_capacity");
    bad_descriptor({cursor, cursor + 16, cursor, 0, target, user, UINT32_MAX - 4},
                   "unsupported_agc_command_capacity");
    bad_descriptor({cursor, cursor + (1ull << 34), cursor, 0, target},
                   "unsupported_agc_command_capacity");
    bad_descriptor({cursor, cursor + 24, cursor + 12, cursor + 8, target},
                   "invalid_agc_command_cursors");
    bad_descriptor({cursor, cursor + 24, cursor + 1, 0, target},
                   "invalid_agc_command_cursors");
    bad_descriptor({0, cursor, 0, 0, target}, "invalid_agc_command_cursors");

    // The allocator can supply CPU staging storage. Recording must not
    // change its visibility or make it valid for the normal GPU allocator.
    constexpr auto scratch = dcb + 2 * map_size;
    engine->map(scratch, map_size, 6);
    ScopedContextOp staged;
    staged.begin({.rdi=dcb, .rsi=3});
    store(dcb, Descriptor{0, 0, 0, 0, target, user, 0});
    check(!staged.advance(*engine, false) && staged.requested == 22);
    store(dcb, Descriptor{scratch, scratch + 128, scratch, 0, target, user, 0});
    check(staged.advance(*engine, true) == scratch);
    std::array<uint8_t, 8> head{};
    engine->read(scratch, head);
    check(std::bit_cast<std::array<uint32_t, 2>>(head) == std::array<uint32_t, 2>{0xc0031068, 3});
    check(!engine->gpu_readable(scratch, 128));
    store(dcb, Descriptor{scratch, scratch + 128, scratch, 0});
    reject(scoped_context_state, {.rdi=dcb}, "invalid_agc_packet_range");
    bad_descriptor({dcb, dcb + 128, dcb, 0}, "invalid_agc_packet_range");
    bad_descriptor({scratch + map_size, scratch + map_size + 20, scratch + map_size, 0},
                   "invalid_agc_packet_range");

    // EventWrite samples only encode the destination. It need not be mapped
    // while the guest is constructing a packet in CPU staging storage.
    constexpr cpu::Registers sample{.rdi=dcb, .rsi=upper | 0x139, .rdx=0x123456789ab8};
    auto event = +[](cpu::Engine& cpu, const cpu::Registers& args) {
        ScopedEventOp op;
        op.begin(args);
        return op.advance(cpu, false);
    };
    reset(2);
    expect(event, {.rdi=dcb, .rsi=0x107, .rdx=1}, {0xc0004600, 0x407});
    reset(2);
    expect(event, {.rdi=dcb, .rsi=0x16, .rdx=1}, {0xc0004600, 0x16});
    reset(3);
    reject(event, sample, "unsupported_agc_command_capacity");
    store(dcb, Descriptor{cursor, cursor + 20, cursor, 0, target, user, 2});
    reject(event, {.rdi=dcb, .rsi=0x40}, "invalid_agc_event_type");
    reject(event, {.rdi=dcb, .rsi=0x38}, "invalid_agc_event_address");
    reject(event, {.rdi=dcb, .rsi=0x39, .rdx=4}, "invalid_agc_event_address");
    ScopedEventOp pending;
    auto request_sample = [&] {
        pending.begin(sample);
        const auto before = snapshot();
        check(!pending.advance(*engine, false) && snapshot() == before);
        check(pending.requested == 6 && pending.dcb == dcb &&
              pending.callback == target && pending.user == user);
    };
    request_sample();
    fail_advance(pending, true, "insufficient_agc_growth");
    request_sample();
    store(dcb, Descriptor{scratch, scratch + 24, scratch, 0, target, user, 2});
    using Packet = std::array<uint32_t, 6>;
    auto packet = [&] {
        std::array<uint8_t, sizeof(Packet)> bytes{};
        engine->read(scratch, bytes);
        return std::bit_cast<Packet>(bytes);
    };
    constexpr Packet sentinel{1, 2, 3, 4, 5, 6};
    store(scratch, sentinel);
    check(pending.advance(*engine, true) == scratch);
    check(packet() == Packet{0xc0024600, 0x139, 0x56789ab8, 0x1234, 5, 6});
    engine->read(dcb + 16, head);
    check(std::bit_cast<uint64_t>(head) == scratch + 16 && !engine->gpu_readable(scratch, 16));

    // The fixed packet dispatcher must offer only exact producer NIDs.
    check(!scoped_fixed_words("tSBxhAPyyt", {}));
    check(!scoped_fixed_words("tSBxhAPyytX", {}));
    check(!scoped_fixed_words(sites[2].nid, {})); // Address patch, not an emit.
    auto bad_fixed = [&](std::string_view nid, cpu::Registers args, std::string_view reason) {
        try { (void)scoped_fixed_words(nid, args); }
        catch (const std::runtime_error& e) { check(reason == e.what()); return; }
        throw std::runtime_error("invalid fixed packet accepted");
    };
    bad_fixed(sites[0].nid, {.rsi=0x1000}, "unsupported_agc_reset_queue");
    bad_fixed(sites[0].nid, {.rdx=16}, "unsupported_agc_reset_queue");
    bad_fixed(sites[1].nid, {.rdx=1}, "unsupported_agc_indirect_address");
    auto grow_fixed = [&](std::string_view nid, cpu::Registers args,
                          std::initializer_list<uint32_t> expected) {
        const auto plan = scoped_fixed_words(nid, args);
        check(plan && plan->size == expected.size());
        ScopedContextOp op;
        auto request = [&] {
            op.begin(args.rdi, *plan);
            store(dcb, Descriptor{0, 0, 0, 0, target, user, 1});
            const auto before = snapshot();
            check(!op.advance(*engine, false) && snapshot() == before);
            check(op.requested == expected.size() + 1 && op.callback == target && op.user == user);
        };
        request();
        const auto end = scratch + expected.size() * 4;
        store(dcb, Descriptor{scratch, end, scratch, 0, target, user, 1});
        store(scratch, sentinel);
        fail_advance(op, true, "insufficient_agc_growth");
        check(packet() == sentinel);
        request();
        store(dcb, Descriptor{scratch, end + 4, scratch, 0, target, user, 1});
        check(op.advance(*engine, true) == scratch);
        auto wanted = sentinel;
        std::copy(expected.begin(), expected.end(), wanted.begin());
        engine->read(dcb + 16, head);
        check(packet() == wanted && std::bit_cast<uint64_t>(head) == end);
    };
    grow_fixed("tSBxhAPyytQ", {.rdi=dcb, .rsi=upper | 17}, {0xc0002f00, 17});
    grow_fixed(sites[0].nid, {.rdi=dcb, .rsi=upper | 0xfff, .rdx=upper | 15}, {0xc0001200, 15});
    grow_fixed(sites[10].nid, {.rdi=dcb, .rsi=upper | 7, .rdx=upper | 8, .rcx=upper | 9, .r8=UINT64_MAX},
               {0xc0031500, 7, 8, 9, 0xa079});
    grow_fixed(sites[11].nid, {.rdi=dcb, .rsi=upper | 120, .rdx=0x100}, {0xc0012d00, 120, 0x22});

    // A draw offset is indivisible. Preserve both the original operands
    // and the reserved tail while a guest callback replaces the DCB.
    for (uint32_t count : {0u, 17u}) {
        constexpr std::string_view nid = "B+aG9DUnTKA";
        const cpu::Registers args{.rdi=dcb, .rsi=upper | 7, .rdx=upper | count,
                                  .rcx=count ? 0x100000100ull : 0x100ull};
        const auto plan = scoped_fixed_words(nid, args);
        check(plan && plan->checked_append && plan->size == 5 && plan->groups[0] == 5);
        check(!scoped_fixed_words("B+aG9DUnTK", args) && !scoped_fixed_words("B+aG9DUnTKAX", args));
        ScopedContextOp op;
        op.begin(dcb, *plan);
        store(dcb, Descriptor{cursor, cursor + 24, cursor, 0, 0, user, 2});
        fail_advance(op, false, "unsupported_agc_command_capacity");
        store(dcb, Descriptor{cursor, cursor + 24, cursor, 0, target, user, UINT32_MAX});
        fail_advance(op, false, "unsupported_agc_command_capacity");
        store(dcb, Descriptor{cursor, cursor + 24, cursor, 0, target, user, 2});
        const auto before = snapshot();
        check(!op.advance(*engine, false) && op.requested == 7 && op.callback == target &&
              op.user == user && before == snapshot());
        auto short_resume = op;
        fail_advance(short_resume, true, "insufficient_agc_growth");
        auto bad_resume = op;
        store(dcb, Descriptor{scratch, scratch + 28, scratch, 0, target, user, 2});
        fail_advance(bad_resume, true, "invalid_agc_packet_range");

        const auto next = cursor + 128;
        store(dcb, Descriptor{next, next + 28, next, 0, target, user, 2});
        const std::array<uint32_t, 5> words{0xc0033500, count ? count : 1u, 7, count, count ? 0u : 0x20u};
        auto expected = snapshot();
        const auto end = next + sizeof(words);
        std::memcpy(expected.data() + 16, &end, sizeof(end));
        std::memcpy(expected.data() + (next - dcb), words.data(), sizeof(words));
        check(op.advance(*engine, true) == next && snapshot() == expected);
        fail_advance(op, true, "invalid_agc_context_resume");

        // An exact fit needs no callback and must produce the same packet.
        store(next, sentinel);
        store(dcb, Descriptor{next, next + 28, next, 0, target, user, 2});
        op.begin(dcb, *plan);
        check(op.advance(*engine, false) == next && !op.requested && !op.callback);
        std::array<uint8_t, sizeof(words)> recorded{};
        engine->read(next, recorded);
        check(std::bit_cast<std::array<uint32_t, 5>>(recorded) == words);

        constexpr auto local = scratch + 128, storage = local + sizeof(Descriptor);
        store(local, Descriptor{storage, storage + 0x400, storage + 0x3f0, storage + 0x400, target});
        op.begin(local, *plan, scratch, {scratch, scratch + map_size});
        fail_advance(op, false, "invalid_agc_scratch_cursor");
        check(!op.requested && !op.callback);
    }

    // An empty command buffer can acquire its first backing through the
    // guest callback. A zero jump target is a placeholder for later patching.
    auto grow_jump = [&](std::string_view nid, cpu::Registers args, std::array<uint32_t, 4> words) {
        const auto plan = scoped_fixed_words(nid, args);
        check(plan && plan->size == 4);
        ScopedContextOp op;
        op.begin(dcb, *plan);
        store(dcb, Descriptor{});
        fail_advance(op, false, "unsupported_agc_command_capacity");
        store(dcb, Descriptor{0, cursor, 0, 0, target, user});
        fail_advance(op, false, "invalid_agc_command_cursors");
        store(dcb, Descriptor{0, 0, 0, 0, target, user});
        const auto before = snapshot();
        check(!op.advance(*engine, false) && op.requested == 4 && op.callback == target &&
              op.user == user && snapshot() == before);
        auto unbound = op;
        store(scratch, sentinel);
        store(dcb, Descriptor{scratch, scratch + 16, scratch, 0, target, user});
        fail_advance(unbound, true, "invalid_agc_packet_range");
        check(packet() == sentinel);
        store(dcb, Descriptor{cursor, cursor + 16, cursor, 0, target, user});
        store(cursor, sentinel);
        check(op.advance(*engine, true) == cursor);
        auto wanted = sentinel;
        std::copy(words.begin(), words.end(), wanted.begin());
        std::array<uint8_t, sizeof(Packet)> bytes{};
        engine->read(cursor, bytes);
        engine->read(dcb + 16, head);
        check(std::bit_cast<Packet>(bytes) == wanted && std::bit_cast<uint64_t>(head) == cursor + 16);
        fail_advance(op, true, "invalid_agc_context_resume");

        constexpr auto local = scratch + 128, storage = local + sizeof(Descriptor);
        store(local, Descriptor{storage, storage + 0x400, storage, storage + 0x400, target});
        op.begin(local, *plan, scratch, {scratch, scratch + map_size});
        check(op.advance(*engine, false) == storage && !engine->gpu_readable(storage, 16));
        std::array<uint8_t, 16> recorded{};
        engine->read(storage, recorded);
        check(std::bit_cast<decltype(words)>(recorded) == words);
    };
    grow_jump("xSAR0LTcRKM", {.rdi=dcb, .rsi=1, .rdx=2, .r9=1}, {0xc0023f00, 0, 0, 0x2f300000});
    grow_jump("e1DFTg+Sd8U", {.rdi=dcb, .rsi=7, .rdx=0x123456780003, .rcx=upper | 12},
              {0xc0023f00, 0x56780000, 0x1234, 0x3f90000c});

    // The scoped recorder and patchers can work on CPU staging memory.
    // Ordinary GPU patchers must reject precisely the same packet.
    for (size_t bank = 0; bank < 3; ++bank) {
        const auto header = headers[bank];
        const auto i = 1 + 3 * bank;
        const cpu::Registers args{.rdi=dcb, .rsi=0x123456780003, .rdx=upper | 0x4002};
        ScopedContextOp list;
        const auto indirect_plan = scoped_fixed_words(sites[i].nid, args);
        check(indirect_plan && indirect_plan->words == scoped_indirect_words(args, header).words);
        list.begin(args.rdi, *indirect_plan);
        store(dcb, Descriptor{0, 0, 0, 0, target, user, 1});
        check(!list.advance(*engine, false) && list.requested == 6);
        store(dcb, Descriptor{scratch, scratch + 24, scratch, 0, target, user, 1});
        store(scratch, sentinel);
        check(list.advance(*engine, true) == scratch);
        engine->read(dcb + 16, head);
        check(std::bit_cast<uint64_t>(head) == scratch + 20 && !engine->gpu_readable(scratch, 20));
        const Packet initial{header, 0x56780000, 0x1234, 0x80000000, 2, 6};
        check(packet() == initial);
        const cpu::Registers address{.rdi=scratch, .rsi=0xabcd98760004};
        for (bool patch_address : {true, false}) {
            try {
                if (patch_address) runtime::indirect::address(*engine, address, header);
                else runtime::indirect::add(*engine, {.rdi=scratch, .rsi=1}, header);
                throw std::runtime_error("unexpected GPU patch on CPU staging memory");
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "invalid_agc_indirect_packet" && packet() == initial);
            }
        }
        reject(ops[2 + 3 * ((bank + 1) % 3)], address, "invalid_agc_indirect_packet");
        check(packet() == initial);
        check(!ops[i+1](*engine, address));
        check(!ops[i+2](*engine, {.rdi=scratch, .rsi=upper | 0x3ffd}));
        reject(ops[i+2], {.rdi=scratch, .rsi=1}, "unsupported_agc_indirect_count");
        check(packet() == Packet{header, 0x98760004, 0xabcd, 0x80000000, 0x3fff, 6});
    }

    // Both a protected cursor and protected packet must leave the original
    // bytes intact, including the two reserved words.
    store(dcb, Descriptor{scratch, scratch + 24, scratch, 0, target, user, 2});
    store(scratch, sentinel);
    engine->protect_data(dcb, map_size, 4);
    reject(event, sample, "agc_cursor_unwritable");
    check(packet() == sentinel);
    engine->protect_data(dcb, map_size, 6);
    engine->protect_data(scratch, map_size, 4);
    reject(event, sample, "agc_packet_unwritable");
    check(packet() == sentinel);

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
