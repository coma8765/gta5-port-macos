#pragma once
#include "runtime/agc_post_sampler_uc.hpp"

#include <string_view>
#include <vector>

namespace agc_post_sampler_uc_fixture {
using namespace ps5;
using namespace ps5::runtime;

class Memory final : public cpu::GuestMemory {
    std::vector<uint8_t> data;

public:
    explicit Memory(size_t extent) : data(extent) {}
    uint64_t deny_read{}, deny_write{};

    bool contains(uint64_t address, uint64_t size) const {
        return address <= data.size() && size <= data.size() - address;
    }

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
        if (!contains(address, bytes.size()) || (deny_read && address == deny_read))
            return cpu::CopyResult::protected_access;
        std::ranges::copy(std::span(data).subspan(address, bytes.size()), bytes.begin());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (!contains(address, bytes.size()) || (deny_write && address == deny_write))
            return cpu::CopyResult::protected_access;
        std::ranges::copy(bytes, data.begin() + address);
        return cpu::CopyResult::ok;
    }
};

class Engine final : public cpu::Engine {
public:
    explicit Engine(size_t extent) : bytes(extent) {}
    Memory bytes;
    cpu::GuestMemory& memory() override { return bytes; }
    bool gpu_readable(uint64_t address, uint64_t extent) const override { return bytes.contains(address, extent); }
    void map(uint64_t, uint64_t, unsigned) override { unexpected(); }
    void write(uint64_t, std::span<const uint8_t>) override { unexpected(); }
    void read(uint64_t, std::span<uint8_t>) override { unexpected(); }
    unsigned create(cpu::Registers) override { unexpected(); }
    void set_r11(unsigned, uint64_t) override { unexpected(); }
    cpu::Exit run(unsigned, uint64_t, std::chrono::steady_clock::time_point, uint64_t) override { unexpected(); }
    bool began_execution() const override { return false; }
    void cancel() override { unexpected(); }

private:
    [[noreturn]] static void unexpected() { throw std::runtime_error("unexpected operation in generated UC fixture"); }
};

inline auto fields(const RegisterList& list) {
    return std::array<uint64_t, 6>{list.packet, list.table, list.count, list.pending, list.capacity, list.drawn};
}
}

inline void agc_post_sampler_uc_test() {
    using namespace agc_post_sampler_uc_fixture;
    constexpr uint64_t dcb = 0x1000, base = 0x4000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t packet = base + 32, table = top - 3 * 4096, sp = 0x2008, source = sp + 0x170;
    constexpr uint64_t layout = 0x3000, destination = table + sizeof(UcPair);
    constexpr CommandAllocation allocation{dcb, base, 1, base + 128, table};
    constexpr PostSamplerUc::Origin origin{allocation, 1, source, layout};
    constexpr UcPair pattern{0x2a9, 0x138}, expected{0x2a9, 0x124}, poison{0x120, 0x1337};
    const cpu::Registers args{.rsp = sp, .rdi = destination, .rsi = source, .rdx = sizeof(UcPair)};
    const cpu::Registers publish{.rsp = sp, .rdi = packet, .rsi = 1};
    Engine engine(top);
    RegisterList active;
    PublishedList saved{indirect::uc};
    PostSamplerUc transaction;
    auto check = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    auto put = [&](uint64_t at, auto value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        check(engine.bytes.write(at, bytes) == cpu::CopyResult::ok, "UC fixture seed failed");
    };
    auto read = [&]<class T>(uint64_t at) {
        std::array<uint8_t, sizeof(T)> bytes{};
        check(engine.bytes.read(at, bytes) == cpu::CopyResult::ok, "UC fixture read failed");
        return std::bit_cast<T>(bytes);
    };
    auto start = [&] {
        transaction.reset();
        engine.bytes.deny_read = engine.bytes.deny_write = 0;
        active = {packet, table, 1, 0, 4};
        saved = PublishedList{indirect::uc};
        put(dcb, std::array{base, top, allocation.end, table});
        put(dcb + 0x41c, uint32_t{4});
        put(packet, indirect::Packet{indirect::uc, uint32_t(table), 0, 0x80000000u, 1});
        put(table, UcPair{0x145, 0xa1});
        put(destination, poison);
        put(layout, pattern);
        put(source, expected);
        check(saved.extend(engine, active), "missing generated UC prefix");
    };
    auto copy = [&](std::optional<cpu::Registers> registers = {}, std::stop_token cancel = {}) {
        return transaction.copy(engine, registers.value_or(args), origin, allocation, active, saved, cancel);
    };
    auto add = [&](std::optional<PostSamplerUc::Origin> owner = {}, std::optional<CommandAllocation> current = {},
                   std::stop_token cancel = {}) {
        return transaction.add(engine, publish, owner.value_or(origin), current.value_or(allocation), active, saved,
                               cancel);
    };
    auto reject = [&](auto operation, std::string_view reason) {
        const auto before_active = fields(active);
        const auto before_saved = fields(saved.list);
        const auto before_bytes = saved.bytes;
        const auto before_packet = read.template operator()<indirect::Packet>(packet);
        const auto before_list = read.template operator()<std::array<UcPair, 2>>(table);
        try {
            operation();
        } catch (const std::runtime_error& error) {
            check(error.what() == reason, error.what());
            check(!transaction.pending() && fields(active) == before_active && fields(saved.list) == before_saved &&
                  saved.bytes == before_bytes && read.template operator()<indirect::Packet>(packet) == before_packet &&
                  read.template operator()<std::array<UcPair, 2>>(table) == before_list,
                  "rejected UC operation changed state or retained authority");
            return;
        }
        throw std::runtime_error("invalid post-sampler UC operation succeeded");
    };
    auto staged = [&] {
        check(copy() == destination && transaction.pending() && active.pending == 1 && active.count == 1 &&
              fields(active) == fields(saved.list) && read.template operator()<UcPair>(destination) == expected &&
              saved.retained(engine), "UC copy did not retain the suffix under the original header count");
    };

    start();
    staged();
    check(add() == 0 && !transaction.pending() && active.pending == 0 && active.count == 2 &&
          fields(active) == fields(saved.list) && saved.retained(engine), "UC add did not publish the original suffix");
    reject([&] { add(); }, "invalid_post_sampler_uc_add");
    reject([&] { copy(); }, "invalid_post_sampler_uc_order");

    start();
    reject([&] { add(); }, "invalid_post_sampler_uc_add");
    reject([&] { copy(); }, "invalid_post_sampler_uc_order");

    start();
    staged();
    reject([&] { copy(); }, "invalid_post_sampler_uc_order");
    reject([&] { add(); }, "invalid_post_sampler_uc_add");

    start();
    engine.bytes.deny_write = destination;
    reject([&] { copy(); }, "memcpy_write_denied");
    engine.bytes.deny_write = 0;
    reject([&] { copy(); }, "invalid_post_sampler_uc_order");
    check(active.pending == 0 && read.template operator()<UcPair>(destination) == poison,
          "denied copy set pending state or modified the destination");

    start();
    engine.bytes.deny_read = source;
    reject([&] { copy(); }, "invalid_post_sampler_uc_source");

    start();
    put(dcb + 0x41c, uint32_t{5});
    reject([&] { copy(); }, "invalid_post_sampler_uc_source");

    start();
    auto wrong_slot = args;
    wrong_slot.rsi += sizeof(UcPair);
    put(wrong_slot.rsi, expected);
    reject([&] { copy(wrong_slot); }, "invalid_post_sampler_uc_copy");

    start();
    put(table, poison);
    reject([&] { copy(); }, "changed_post_sampler_uc_list");

    start();
    staged();
    auto wrong_owner = origin;
    ++wrong_owner.invocation;
    reject([&] { add(wrong_owner); }, "invalid_post_sampler_uc_add");
    reject([&] { add(); }, "invalid_post_sampler_uc_add");

    start();
    staged();
    auto reused = allocation;
    ++reused.generation;
    reject([&] { add(origin, reused); }, "invalid_post_sampler_uc_list");

    start();
    staged();
    put(destination, poison);
    reject([&] { add(); }, "changed_post_sampler_uc_list");

    start();
    staged();
    put(source, poison);
    reject([&] { add(); }, "invalid_post_sampler_uc_source");

    start();
    staged();
    engine.bytes.deny_write = packet + 16;
    reject([&] { add(); }, "agc_packet_unwritable");
    engine.bytes.deny_write = 0;
    reject([&] { add(); }, "invalid_post_sampler_uc_add");

    std::stop_source cancelled;
    cancelled.request_stop();
    start();
    reject([&] { copy(args, cancelled.get_token()); }, "invalid_post_sampler_uc_copy");
    start();
    staged();
    reject([&] { add(origin, allocation, cancelled.get_token()); }, "invalid_post_sampler_uc_add");
    reject([&] { add(); }, "invalid_post_sampler_uc_add");

    start();
    staged();
    transaction.reset();
    reject([&] { add(); }, "invalid_post_sampler_uc_add");
}
