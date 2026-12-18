#include "runtime/agc_dynamic.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 0x4000;
constexpr uint64_t dcb = 0x30000;
constexpr uint64_t other_dcb = 0x50000;
constexpr uint64_t dcb_bottom = dcb + 0x100;
constexpr uint64_t other_bottom = other_dcb + 0x100;
constexpr uint64_t cx_table = 0x70000;
constexpr uint64_t sh_table = 0x80000;
constexpr uint64_t uc_table = 0x90000;
constexpr uint64_t cx_suffix = cx_table + 8;
constexpr uint64_t sh_suffix = sh_table + 8;
constexpr uint64_t uc_suffix = uc_table + 8;
constexpr uint64_t other_table = 0xd0000;
constexpr uint64_t cx_source = 0xe0000;
constexpr uint64_t sh_source = 0xf0000;
constexpr uint64_t uc_source = 0x100000;
constexpr uint64_t suffix_source = 0x110000;
constexpr uint64_t other_source = 0x120000;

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

void make_dcb(cpu::Engine& engine, uint64_t address, uint64_t bottom) {
    const std::array<uint64_t, 7> descriptor{bottom, address + page, bottom, address + page, 0, 0, 0};
    put(engine, address, descriptor);
}

struct Addresses {
    uint64_t table;
    uint64_t source;
    uint32_t header;
};

void map_region(cpu::Engine& engine, uint64_t address) {
    engine.map(address, page, 6);
    engine.protect_data(address, page, 6);
}

DynamicAgcList& populate(DynamicAgcState& state, cpu::Engine& engine, uint64_t dcb_address,
                         const Addresses& addresses, uint32_t value) {
    auto& list = state.indirect(engine, {.rdi = dcb_address, .rsi = addresses.table, .rdx = 0},
                                addresses.header);
    put(engine, addresses.source, std::array<uint32_t, 2>{value, value + 1});
    require(state.copy(engine, {.rdi = addresses.table, .rsi = addresses.source, .rdx = 8}),
            "register copy was not claimed");
    state.add(engine, {.rdi = list.packet, .rsi = 1}, addresses.header);
    require(list.count == 1 && !list.pending, "register add state mismatch");
    return list;
}

std::array<uint32_t, 3> draw_words(cpu::Engine& engine, uint64_t packet) {
    return get<std::array<uint32_t, 3>>(engine, packet);
}

void test_two_draw_generations() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    map_region(engine, dcb);
    map_region(engine, other_dcb);
    for (const auto address : {cx_table, sh_table, uc_table, other_table, cx_source, sh_source,
                               uc_source, suffix_source, other_source})
        map_region(engine, address);
    make_dcb(engine, dcb, dcb_bottom);
    make_dcb(engine, other_dcb, other_bottom);

    DynamicAgcState state;
    const auto old_cx_packet =
        populate(state, engine, dcb, {cx_table, cx_source, indirect::cx}, 0x1100).packet;
    const auto old_sh_packet =
        populate(state, engine, dcb, {sh_table, sh_source, indirect::sh}, 0x2200).packet;
    const auto old_uc_packet =
        populate(state, engine, dcb, {uc_table, uc_source, indirect::uc}, 0x3300).packet;
    const auto old_cx_packet_words = get<std::array<uint32_t, 5>>(engine, old_cx_packet);
    const auto old_sh_packet_words = get<std::array<uint32_t, 5>>(engine, old_sh_packet);
    const auto old_uc_packet_words = get<std::array<uint32_t, 5>>(engine, old_uc_packet);
    const auto old_cx_prefix = get<std::array<uint32_t, 2>>(engine, cx_table);
    const auto old_sh_prefix = get<std::array<uint32_t, 2>>(engine, sh_table);
    const auto old_uc_prefix = get<std::array<uint32_t, 2>>(engine, uc_table);
    const auto first_cursor = state.cursor(engine, dcb);

    const auto first_draw = state.draw(engine, {.rdi = dcb, .rsi = 6, .rdx = 0x40000000});
    require(first_draw == first_cursor && draw_words(engine, first_draw) ==
                std::array<uint32_t, 3>{0xc0012d00, 6, 2}, "first draw packet mismatch");
    require(!state.lookup(old_cx_packet, indirect::cx)->drawn &&
                !state.lookup(old_sh_packet, indirect::sh)->drawn &&
                !state.lookup(old_uc_packet, indirect::uc)->drawn,
            "draw committed before return");
    const auto first_end = state.cursor(engine, dcb);
    require(first_end == first_cursor + 12, "first draw cursor mismatch");
    bool rejected_bad_token = false;
    try {
        state.commit_draw(engine, dcb, first_draw, 7);
    } catch (const std::runtime_error&) {
        rejected_bad_token = true;
    }
    require(rejected_bad_token && !state.lookup(old_cx_packet, indirect::cx)->drawn &&
                !state.last_draw(),
            "invalid draw token mutated state");
    state.commit_draw(engine, dcb, first_draw, 6);
    require(state.lookup(old_cx_packet, indirect::cx)->drawn &&
                state.lookup(old_sh_packet, indirect::sh)->drawn &&
                state.lookup(old_uc_packet, indirect::uc)->drawn,
            "first draw commit missing");

    const auto new_cx_packet = populate(state, engine, dcb,
                                         {cx_suffix, suffix_source, indirect::cx}, 0x4400).packet;
    const auto new_sh_packet = populate(state, engine, dcb,
                                         {sh_suffix, suffix_source + 8, indirect::sh}, 0x5500).packet;
    const auto new_uc_packet = populate(state, engine, dcb,
                                         {uc_suffix, suffix_source + 16, indirect::uc}, 0x6600).packet;
    require(new_cx_packet == first_end && new_sh_packet > new_cx_packet && new_uc_packet > new_sh_packet,
            "new list packets did not form a suffix");
    require(state.lookup(old_cx_packet, indirect::cx)->drawn &&
                state.lookup(old_sh_packet, indirect::sh)->drawn &&
                state.lookup(old_uc_packet, indirect::uc)->drawn,
            "first list was not retained");
    require(get<std::array<uint32_t, 5>>(engine, old_cx_packet) == old_cx_packet_words &&
                get<std::array<uint32_t, 5>>(engine, old_sh_packet) == old_sh_packet_words &&
                get<std::array<uint32_t, 5>>(engine, old_uc_packet) == old_uc_packet_words &&
                get<std::array<uint32_t, 2>>(engine, cx_table) == old_cx_prefix &&
                get<std::array<uint32_t, 2>>(engine, sh_table) == old_sh_prefix &&
                get<std::array<uint32_t, 2>>(engine, uc_table) == old_uc_prefix,
            "first register prefixes changed");
    require(!state.lookup(new_cx_packet, indirect::cx)->drawn &&
                !state.lookup(new_sh_packet, indirect::sh)->drawn &&
                !state.lookup(new_uc_packet, indirect::uc)->drawn,
            "new lists marked drawn early");

    const auto second_cursor = state.cursor(engine, dcb);
    const auto second_draw = state.draw(engine, {.rdi = dcb, .rsi = 12, .rdx = 0x40000000});
    require(second_draw == second_cursor && draw_words(engine, second_draw) ==
                std::array<uint32_t, 3>{0xc0012d00, 12, 2}, "second draw packet mismatch");
    require(!state.lookup(new_cx_packet, indirect::cx)->drawn &&
                !state.lookup(new_sh_packet, indirect::sh)->drawn &&
                !state.lookup(new_uc_packet, indirect::uc)->drawn,
            "second draw committed before return");
    state.commit_draw(dcb);
    require(state.lookup(new_cx_packet, indirect::cx)->drawn &&
                state.lookup(new_sh_packet, indirect::sh)->drawn &&
                state.lookup(new_uc_packet, indirect::uc)->drawn,
            "second draw commit missing");
    require(state.cursor(engine, dcb) == second_cursor + 12, "second draw cursor mismatch");

    auto& other = populate(state, engine, other_dcb, {other_table, other_source, indirect::cx}, 0x7700);
    const auto other_packet = other.packet;
    state.reset(dcb);
    require(!state.lookup(old_cx_packet, indirect::cx) && !state.lookup(new_cx_packet, indirect::cx),
            "reset retained the retired DCB");
    require(state.lookup(other_packet, indirect::cx) != nullptr, "reset retired another DCB");
}
}

int main() {
    test_two_draw_generations();
}
