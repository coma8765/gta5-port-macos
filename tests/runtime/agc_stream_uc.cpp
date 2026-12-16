#include "runtime/agc_stream_uc.hpp"
#include "runtime/agc_builder.hpp"

using namespace ps5;
using namespace ps5::runtime;

int main() {
    constexpr uint64_t table = 0x100000, packet = table + 256, slot = table + 16;
    constexpr uint64_t sp = table + 1024, dcb = table + 2048, source = sp + 0x170;
    constexpr auto word = std::bit_cast<uint64_t>(UcPair{0x123, 4});
    auto engine = cpu::unicorn();
    engine->map(table, 16384, 6);
    engine->protect_data(table, 16384, 6);
    auto put = [&](uint64_t at, auto data) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    auto read = [&](uint64_t at) {
        std::array<uint8_t, 8> bytes{};
        engine->read(at, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    put(source, word);
    MainCall main{};
    auto& restore = main.stream_restore.context;
    restore.sp = sp + 0x140;
    const UcOwner owner{UcOperation::state, &restore, &main.nested_surface, dcb};
    const PlatformCall copy{Service::uc_copy, 0, 0, sp, 1, source};
    const PlatformCall add{Service::uc_add, 0, 0, sp, 1, source};
    const cpu::Registers args{.rsp = sp, .rdi = slot, .rsi = source, .rdx = sizeof(UcPair)};
    const cpu::Registers publish{.rsp = sp, .rdi = packet, .rsi = 1};
    StreamUcSequence sequence;
    RegisterList active;
    PublishedList saved{indirect::uc};
    auto start = [&] {
        sequence = {};
        active = {packet, table, 2, 0, 4};
        saved = PublishedList{indirect::uc};
        put(packet, indirect::Packet{indirect::uc, uint32_t(table), 0, 0x80000000u, 2});
        put(table, word);
        put(slot, ~word);
        if (!saved.extend(*engine, active)) throw std::runtime_error("missing UC prefix");
    };
    auto expect = [&](uint64_t count, uint64_t pending, uint64_t data) {
        indirect::verify_list(*engine, packet, indirect::uc, table, count);
        if (active.count != count || saved.list.count != count || active.pending != pending ||
            saved.list.pending != pending || read(slot) != data || !saved.retained(*engine))
            throw std::runtime_error("wrong UC publication");
    };
    auto reject = [](auto operation, std::string_view reason = "invalid_uc_pair_add") {
        try { operation(); }
        catch (const std::runtime_error& error) {
            if (reason == error.what()) return;
            throw;
        }
        throw std::runtime_error("unexpected UC success");
    };
    auto copied = [&] {
        sequence.begin({});
        if (!stream_config_call(copy, restore.sp, active, saved.list) ||
            sequence.copy_stream(*engine, args, source, owner, active, saved, {}) != slot ||
            !stream_config_call(add, restore.sp, active, saved.list))
            throw std::runtime_error("invalid restore sequence");
        expect(2, 1, word);
    };
    auto publish_pair = [&](UcOwner producer, std::stop_token cancel = {}) {
        return sequence.add(*engine, publish, source, read(source), producer, active, &saved, cancel);
    };
    std::stop_source stopped;
    stopped.request_stop();
    start();
    reject([&] { sequence.copy_stream(*engine, args, source, owner, active, saved, stopped.get_token()); },
           "invalid_register_copy");
    expect(2, 0, ~word);
    engine->protect_data(table, 16384, 4);
    reject([&] { sequence.copy_stream(*engine, args, source, owner, active, saved, {}); },
           "memcpy_write_denied");
    expect(2, 0, ~word);
    engine->protect_data(table, 16384, 6);
    ++active.capacity;
    reject([&] { sequence.copy_stream(*engine, args, source, owner, active, saved, {}); },
           "changed_published_registers");
    --active.capacity;
    expect(2, 0, ~word);

    auto expired = [&] {
        reject([&] { publish_pair(owner); });
        expect(2, 1, word);
    };
    start();
    copied();
    sequence.begin({});
    sequence.begin({}); // an intervening dispatch consumed the immediate successor
    expired();
    start();
    copied();
    sequence = {};
    expired();
    start();
    copied();
    sequence.begin(stopped.get_token());
    expired();
    start();
    copied();
    sequence.begin({});
    reject([&] { publish_pair(owner, stopped.get_token()); });
    expired();
    start();
    copied();
    sequence.begin({});
    engine->protect_data(table, 16384, 4);
    reject([&] { publish_pair(owner); }, "agc_packet_unwritable");
    engine->protect_data(table, 16384, 6);
    expired();
    for (auto foreign : {UcOwner{UcOperation::topology, owner.context, owner.target, dcb},
                         UcOwner{owner.operation, &main.next_state.context, owner.target, dcb},
                         UcOwner{owner.operation, owner.context, &main.direct_surface, dcb},
                         UcOwner{owner.operation, owner.context, owner.target, dcb + 8}}) {
        start();
        copied();
        sequence.begin({});
        reject([&] { publish_pair(foreign); });
        expired();
    }
    start();
    copied();
    sequence.begin({});
    put(slot, ~word);
    reject([&] { publish_pair(owner); }, "changed_published_registers");
    if (read(slot) != ~word) throw std::runtime_error("rejection replaced guest data");
    put(slot, word);
    expired();

    start();
    copied();
    sequence.begin({});
    if (publish_pair(owner)) throw std::runtime_error("UC add failed");
    expect(3, 0, word);
    reject([&] { publish_pair(owner); });
    expect(3, 0, word);

    // Ordinary callers retain their existing pending-pair lifetime.
    start();
    services::guest_memcpy(engine->memory(), slot, source, sizeof(UcPair));
    active.pending = 1;
    auto other = owner;
    other.context = &main.next_state.context;
    sequence.copied(sp, source, word, other, active);
    sequence.begin({});
    sequence.begin({});
    if (sequence.add(*engine, publish, source, word, other, active, nullptr, {}))
        throw std::runtime_error("ordinary UC publication failed");
    indirect::verify_list(*engine, packet, indirect::uc, table, 3);
}
