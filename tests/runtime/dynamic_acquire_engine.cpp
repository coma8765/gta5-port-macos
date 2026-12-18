#include "runtime/agc_acquire.hpp"
#include "runtime/agc_dynamic.hpp"

#include <algorithm>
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
constexpr uint64_t dcb_other = dcb + 0x100;
constexpr uint64_t dcb_limit = dcb + 0x200;
constexpr uint64_t dcb_saturate = dcb + 0x300;
constexpr uint64_t dcb_last = dcb + 0x400;
constexpr uint64_t buffer_size = 0x4000;
constexpr uint64_t cursor = base + 0x100;
constexpr uint64_t last_page = (1ull << 40) - 1;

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

void reject_exact(auto&& action, const char* expected, const char* message) {
    try { action(); }
    catch (const std::runtime_error& error) {
        require(error.what() == std::string_view(expected), message);
        return;
    }
    throw std::runtime_error(message);
}

using Descriptor = std::array<uint64_t, 7>;
using Packet = std::array<uint32_t, 8>;

void set_dcb(cpu::Engine& engine, uint64_t address, uint64_t up, uint64_t down) {
    put(engine, address, Descriptor{base, base + buffer_size, up, down, 0, 0, 0});
}

Packet expected_packet(const cpu::Registers& args, uint32_t poll) {
    const auto cb_db_op = uint32_t(args.rdx);
    const auto gcr_control = uint32_t(args.rcx);
    const auto requested = args.r8;
    const bool whole_range = (cb_db_op & 0x04004000u) != 0;
    const auto page_number = whole_range ? uint64_t{1} : requested >> 8;
    const auto low = requested & 0xff;
    const auto blocks = !whole_range && args.r9 <= (last_page << 8) - low
        ? (args.r9 + low + 0xff) >> 8
        : page_number < last_page ? last_page - page_number : 0;
    const auto control = (uint32_t(args.rsi) & 1u) << 31 | (cb_db_op & 0x06007fc0u);
    const auto gcr = (gcr_control & 0x7ffffu) | ((gcr_control & 0x4000u) << 1);
    return {0xc0065800, control, uint32_t(blocks), uint32_t(blocks >> 32) & 0xff,
            uint32_t(page_number), uint32_t(page_number >> 32) & 0xffffff,
            std::min(poll >> 4, 0xffffu), gcr};
}

void prepare(cpu::Engine& engine) {
    engine.map(dcb, page, 6);
    engine.map(base, page, 6);
    engine.map(stack, page, 6);
    engine.protect_data(base, page, 6);
    set_dcb(engine, dcb, cursor, base + buffer_size);
    put(engine, stack + 8, uint32_t{0x190});
}

void check_packet(cpu::Engine& engine, uint64_t buffer, uint64_t expected_cursor,
                  const cpu::Registers& args, uint32_t poll) {
    require(buffer == expected_cursor && get<uint64_t>(engine, args.rdi + 16) == expected_cursor + 32,
            "acquire cursor mismatch");
    require(get<Packet>(engine, buffer) == expected_packet(args, poll), "acquire packet mismatch");
}

void test_full_abi() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    prepare(engine);

    const cpu::Registers normal{.rsp = stack, .rdi = dcb, .rsi = 0x101,
                                .rdx = 0xdead000000000040ull, .rcx = 0xabc04001ull,
                                .r8 = 0x123456789a, .r9 = 0x101};
    const auto packet = agc_acquire_standalone(engine, normal);
    check_packet(engine, packet, cursor, normal, 0x190);
    require(get<Packet>(engine, packet) ==
                Packet{0xc0065800, 0x80000040, 2, 0, 0x12345678, 0, 0x19, 0xc001},
            "non-whole acquire literal packet mismatch");

    set_dcb(engine, dcb_other, cursor, base + buffer_size);
    const cpu::Registers zero{.rsp = stack, .rdi = dcb_other, .rsi = 2,
                              .rdx = 0x12340000, .rcx = 0, .r8 = 0x12345, .r9 = 0};
    const auto zero_packet = agc_acquire_standalone(engine, zero);
    check_packet(engine, zero_packet, cursor, zero, 0x190);
    require(get<Packet>(engine, zero_packet) ==
                Packet{0xc0065800, 0x02000000, 1, 0, 0x123, 0, 0x19, 0},
            "zero-size unaligned literal packet mismatch");

    set_dcb(engine, dcb_limit, cursor, base + buffer_size);
    const cpu::Registers whole{.rsp = stack, .rdi = dcb_limit, .rsi = 0xff,
                               .rdx = 0xbeef000004004000ull, .rcx = 0x12344001ull,
                               .r8 = UINT64_MAX, .r9 = UINT64_MAX};
    put(engine, stack + 8, uint32_t{0x1000000});
    const auto whole_packet = agc_acquire_standalone(engine, whole);
    check_packet(engine, whole_packet, cursor, whole, 0x1000000);
    require(get<Packet>(engine, whole_packet) ==
                Packet{0xc0065800, 0x84004000, 0xfffffffe, 0xff, 1, 0, 0xffff, 0x4c001},
            "whole-range literal packet mismatch");

    put(engine, stack + 8, uint32_t{0x190});
    set_dcb(engine, dcb_saturate, cursor, base + buffer_size);
    const cpu::Registers saturated{.rsp = stack, .rdi = dcb_saturate, .rsi = 0,
                                   .rdx = 0, .rcx = 0, .r8 = 0x100, .r9 = UINT64_MAX};
    const auto saturated_packet = agc_acquire_standalone(engine, saturated);
    check_packet(engine, saturated_packet, cursor, saturated, 0x190);
    require(get<Packet>(engine, saturated_packet) ==
                Packet{0xc0065800, 0, 0xfffffffe, 0xff, 1, 0, 0x19, 0},
            "non-whole saturation packet mismatch");

    set_dcb(engine, dcb_last, cursor, base + buffer_size);
    const cpu::Registers last{.rsp = stack, .rdi = dcb_last, .rsi = 0,
                              .rdx = 0, .rcx = 0, .r8 = last_page << 8, .r9 = UINT64_MAX};
    const auto last_packet = agc_acquire_standalone(engine, last);
    check_packet(engine, last_packet, cursor, last, 0x190);
    require(get<Packet>(engine, last_packet) ==
                Packet{0xc0065800, 0, 0, 0, 0xffffffff, 0xff, 0x19, 0},
            "last-page saturation packet mismatch");
}

void test_failure_atomicity() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    prepare(engine);
    const auto before = get<Descriptor>(engine, dcb);
    const auto sentinel = uint32_t{0xdeadbeef};
    put(engine, cursor, sentinel);
    const cpu::Registers valid{.rsp = stack, .rdi = dcb, .rsi = 0,
                               .rdx = 0, .rcx = 0, .r8 = 0x100, .r9 = 32};
    auto no_stack = valid;
    no_stack.rsp = stack + page;
    reject([&] { agc_acquire_standalone(engine, no_stack); }, "unreadable poll accepted");
    require(get<Descriptor>(engine, dcb) == before && get<uint32_t>(engine, cursor) == sentinel,
            "stack failure changed DCB or packet");

    auto no_capacity = valid;
    set_dcb(engine, dcb, cursor, cursor + 16);
    reject([&] { agc_acquire_standalone(engine, no_capacity); }, "insufficient DCB capacity accepted");
    require(get<uint64_t>(engine, dcb + 16) == cursor && get<uint32_t>(engine, cursor) == sentinel,
            "capacity failure changed DCB or packet");

    set_dcb(engine, dcb, cursor, base + buffer_size);
    put(engine, stack + 8, uint32_t{0});
    const cpu::Registers strict_global{.rsp = stack, .rdi = dcb, .rsi = 0,
                                       .rdx = 0x7fc0, .rcx = 0xc3a1,
                                       .r8 = 0x100, .r9 = UINT64_MAX};
    reject_exact([&] { agc_acquire(engine, strict_global, 0, false); }, "invalid_agc_acquire_poll",
                 "invalid poll accepted or wrong diagnostic");
    require(get<uint64_t>(engine, dcb + 16) == cursor && get<uint32_t>(engine, cursor) == sentinel,
            "poll failure changed DCB or packet");
}

void test_dynamic_scratch_dispatch() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    constexpr uint64_t cpu_base = 0x400000;
    constexpr uint64_t frame = cpu_base + 0x1810;
    constexpr uint64_t descriptor = frame - 0x468;
    constexpr uint64_t bottom = descriptor + 56;
    constexpr uint64_t top = bottom + 0x400;
    constexpr uint64_t gpu_base = 0x800000;
    constexpr uint64_t gpu_top = gpu_base + 4 * 1024 * 1024;
    constexpr uint64_t scratch_dcb = gpu_base + 0x100;
    constexpr uint64_t copied = gpu_base + 0x2000;
    constexpr uint64_t callback = 0x822bb0;
    engine.map(cpu_base, page, 6);
    engine.map(stack, page, 6);
    engine.map(gpu_base, 4 * 1024 * 1024, 6);
    engine.protect_data(gpu_base, 4 * 1024 * 1024, 6);
    put(engine, descriptor, std::array<uint64_t, 7>{bottom, top, bottom, top, callback, 0,
                                                    0xa5a5a5a500000000ull});
    put(engine, bottom, std::array<uint32_t, 37>{});
    put(engine, scratch_dcb, std::array<uint64_t, 7>{gpu_base, gpu_top, copied,
                                                     gpu_top - 0x1000, 0, 0, 0});
    put(engine, descriptor + 32, callback);

    DynamicScratchState active;
    const cpu::Registers nop{.rsp = frame - 0x488, .rdi = descriptor, .rsi = 10, .rbp = frame};
    active.scratch(engine, nop, ScratchOp::nop);
    put(engine, stack + 8, uint32_t{0x190});
    reject_exact([&] { active.acquire(engine, {.rsp = stack, .rdi = scratch_dcb, .rsi = 0,
                                                .rdx = 0, .rcx = 0, .r8 = 0x100, .r9 = 32}); },
                 "invalid_dynamic_scratch_acquire", "active unreleased scratch accepted");

    DynamicScratchState inactive;
    const cpu::Registers standalone{.rsp = stack, .rdi = scratch_dcb, .rsi = 0,
                                   .rdx = 0, .rcx = 0, .r8 = 0x100, .r9 = 32};
    const auto packet = inactive.acquire(engine, standalone);
    require(packet == copied && !inactive.active(), "inactive scratch did not use standalone acquire");
}
}

int main() {
    test_full_abi();
    test_failure_atomicity();
    test_dynamic_scratch_dispatch();
}
