#include "runtime/agc_dynamic.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t dcb = 0x100000;
constexpr uint64_t base = 0x200000;
constexpr uint64_t stack = 0x300000;
constexpr uint64_t cursor = base + 0x100;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

template<class T>
T get(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    require(engine.memory().read(address, bytes) == cpu::CopyResult::ok, "readback failed");
    return std::bit_cast<T>(bytes);
}

void reject(auto&& action, const char* message) {
    try { action(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}

void reject_exact(auto&& action, std::string_view expected, const char* message) {
    try { action(); }
    catch (const std::runtime_error& error) {
        require(error.what() == expected, message);
        return;
    }
    throw std::runtime_error(message);
}

using Descriptor = std::array<uint64_t, 7>;
using Packet = std::array<uint32_t, 8>;

void set_dcb(cpu::Engine& engine, uint64_t up, uint64_t down = base + page) {
    put(engine, dcb, Descriptor{base, base + page, up, down, 0, 0, 0});
}

void stack_record(cpu::Engine& engine, uint8_t data_select, uint64_t data,
                  uint16_t gds_offset, uint16_t gds_size, uint8_t interrupt,
                  uint32_t context) {
    put(engine, stack + 8, data_select);
    put(engine, stack + 16, data);
    put(engine, stack + 24, gds_offset);
    put(engine, stack + 32, gds_size);
    put(engine, stack + 40, interrupt);
    put(engine, stack + 48, context);
}

void test_literal_packets_and_inactive_state() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, page, 6);
    engine.map(base, page, 6);
    engine.map(stack, page, 6);
    engine.protect_data(base, page, 6);
    set_dcb(engine, cursor);
    DynamicScratchState state;

    stack_record(engine, 0, 0x1122334455667788ull, 0, 0, 1, 0x12345678);
    const cpu::Registers below{.rsp = stack, .rdi = dcb, .rsi = 0x2e, .rdx = 0x100,
                               .rcx = 7, .r8 = 7, .r9 = 0x123456789abc};
    require(state.scratch(engine, below, ScratchOp::release) == cursor, "below-threshold release cursor");
    require(get<Packet>(engine, cursor) ==
                Packet{0xc0064900, 0x0630052e, 0x01030000, 0x56789abc, 0x1234,
                       0x55667788, 0x11223344, 0x02345678},
            "below-threshold literal packet");
    const auto second = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 0, 0x0102030405060708ull, 0, 0, 9, UINT32_MAX);
    const cpu::Registers widths{.rsp = stack, .rdi = dcb, .rsi = 0x7f, .rdx = 0x2a5,
                                .rcx = 7, .r8 = 7, .r9 = 0x1000000000000001ull};
    require(state.scratch(engine, widths, ScratchOp::release) == second, "width release cursor");
    require(get<Packet>(engine, second) ==
                Packet{0xc0064900, 0x062a563f, 0x01030000, 0, 0x10000000, 0x05060708,
                       0x01020304, 0x07ffffff},
            "width/alignment literal packet");

    const auto third = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 2, 0xaabbccddeeff0011ull, 0, 0, 1, 0);
    const cpu::Registers align8{.rsp = stack, .rdi = dcb, .rsi = 0x11, .rdx = 0x40,
                                .rcx = 1, .r8 = 1, .r9 = 0x123456789abc};
    require(state.scratch(engine, align8, ScratchOp::release) == third, "8-byte alignment cursor");
    require(get<Packet>(engine, third) ==
                Packet{0xc0064900, 0x02040511, 0x41010000, 0x56789ab8, 0x1234,
                       0xeeff0011, 0xaabbccdd, 0},
            "8-byte alignment literal packet");

    const auto fourth = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 5, 0xffffeeeeeeeeeeeeull, 0xabcd, 0x1234, 1, 3);
    const cpu::Registers gds{.rsp = stack, .rdi = dcb, .rsi = 0x2f, .rdx = 0x100,
                             .rcx = 2, .r8 = 0, .r9 = 0x12347};
    require(state.scratch(engine, gds, ScratchOp::release) == fourth, "GDS release cursor");
    require(get<Packet>(engine, fourth) ==
                Packet{0xc0064900, 0x0030062f, 0xa1020000, 0x12344, 0,
                       0x1234abcd, 0, 3},
            "GDS literal packet");

    const auto fifth = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 5, UINT64_MAX, 0xabcd, 0x1234, 4, UINT32_MAX);
    const cpu::Registers interrupt{.rsp = stack, .rdi = dcb, .rsi = 0x30, .rdx = 0,
                                   .rcx = 0, .r8 = 3, .r9 = 0x123456789abc};
    require(state.scratch(engine, interrupt, ScratchOp::release) == fifth, "interrupt release cursor");
    require(get<Packet>(engine, fifth) ==
                Packet{0xc0064900, 0x06000630, 0xa4000000, 0, 0, 0, 0, 0x07ffffff},
            "interrupt override literal packet");

    const auto sixth = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 0, 0x8877665544332211ull, 0, 0, 1, 0x55);
    const cpu::Registers action_above_mask{.rsp = stack, .rdi = dcb, .rsi = 0x40,
                                           .rdx = 0, .rcx = 0, .r8 = 0,
                                           .r9 = 0x1003};
    require(state.scratch(engine, action_above_mask, ScratchOp::release) == sixth,
            "0x40 release cursor");
    require(get<Packet>(engine, sixth) ==
                Packet{0xc0064900, 0x00000600, 0x01000000, 0x1000, 0,
                       0x44332211, 0x88776655, 0x55},
            "pre-mask 0x40 event-index literal packet");

    const auto seventh = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 0, 0x1020304050607080ull, 0, 0, 2, 0x66);
    const cpu::Registers action_ff{.rsp = stack, .rdi = dcb, .rsi = 0xff,
                                   .rdx = 1, .rcx = 3, .r8 = 2,
                                   .r9 = 0x2007};
    require(state.scratch(engine, action_ff, ScratchOp::release) == seventh,
            "0xff release cursor");
    require(get<Packet>(engine, seventh) ==
                Packet{0xc0064900, 0x0400163f, 0x02030000, 0x2004, 0,
                       0x50607080, 0x10203040, 0x66},
            "pre-mask 0xff event-index literal packet");

    const auto eighth = get<uint64_t>(engine, dcb + 16);
    stack_record(engine, 0, 0x0101010102020202ull, 0, 0, 1, 0x77);
    const cpu::Registers action_high_bits{.rsp = stack, .rdi = dcb, .rsi = 0x12f,
                                          .rdx = 0x10, .rcx = 0, .r8 = 1,
                                          .r9 = 0x3003};
    require(state.scratch(engine, action_high_bits, ScratchOp::release) == eighth,
            "0x12f release cursor");
    require(get<Packet>(engine, eighth) ==
                Packet{0xc0064900, 0x0201062f, 0x01000000, 0x3000, 0,
                       0x02020202, 0x01010101, 0x77},
            "pre-mask 0x12f event-index literal packet");
    require(!state.active(), "inactive release changed scratch state");
}

void test_failure_atomicity() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, page, 6);
    engine.map(base, page, 6);
    engine.map(stack, page, 6);
    engine.protect_data(base, page, 6);
    set_dcb(engine, cursor);
    stack_record(engine, 0, 1, 0, 0, 1, 0);
    const auto before = get<Descriptor>(engine, dcb);
    put(engine, cursor, uint32_t{0xdeadbeef});
    const cpu::Registers valid{.rsp = stack, .rdi = dcb, .rsi = 0x20, .rdx = 0,
                               .rcx = 0, .r8 = 0, .r9 = 0x100};
    auto unreadable = valid;
    unreadable.rsp = stack + page;
    reject([&] { agc_release_standalone(engine, unreadable); }, "unreadable release stack accepted");
    require(get<Descriptor>(engine, dcb) == before && get<uint32_t>(engine, cursor) == 0xdeadbeef,
            "stack failure changed DCB or packet");

    set_dcb(engine, cursor, cursor + 16);
    reject([&] { agc_release_standalone(engine, valid); }, "release capacity failure accepted");
    require(get<uint64_t>(engine, dcb + 16) == cursor && get<uint32_t>(engine, cursor) == 0xdeadbeef,
            "capacity failure changed DCB or packet");

    auto overflow = valid;
    overflow.rsp = UINT64_MAX - 51;
    set_dcb(engine, cursor);
    reject_exact([&] { agc_release_standalone(engine, overflow); }, "invalid_agc_release_stack",
                 "release stack overflow accepted or wrong diagnostic");
    require(get<uint64_t>(engine, dcb + 16) == cursor, "overflow failure changed DCB");
}

void test_active_wrong_descriptor() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    constexpr uint64_t cpu_base = 0x400000;
    constexpr uint64_t frame = cpu_base + 0x1810;
    constexpr uint64_t descriptor = frame - 0x468;
    constexpr uint64_t bottom = descriptor + 56;
    constexpr uint64_t top = bottom + 0x400;
    constexpr uint64_t callback = 0x822bb0;
    engine.map(cpu_base, page, 6);
    engine.map(stack, page, 6);
    put(engine, descriptor, Descriptor{bottom, top, bottom, top, callback, 0, 0});
    put(engine, descriptor + 32, callback);
    put(engine, bottom, std::array<uint32_t, 37>{});
    DynamicScratchState state;
    state.scratch(engine, {.rsp = frame - 0x488, .rdi = descriptor, .rsi = 10, .rbp = frame}, ScratchOp::nop);
    stack_record(engine, 0, 1, 0, 0, 1, 0);
    reject_exact([&] { state.scratch(engine,
                                     {.rsp = stack, .rdi = descriptor + 8, .rsi = 0x14},
                                     ScratchOp::release); },
                 "invalid_dynamic_scratch_descriptor", "active wrong descriptor accepted");
}
}

int main() {
    test_literal_packets_and_inactive_state();
    test_failure_atomicity();
    test_active_wrong_descriptor();
}
