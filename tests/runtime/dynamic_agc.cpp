#include "runtime/agc_dynamic.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

template<uint32_t Header>
void exercise_dynamic_lists() {
    constexpr uint64_t descriptor = 0x20000;
    constexpr uint64_t dcb = 0x30000;
    constexpr uint64_t table = 0x50000;
    constexpr uint64_t source = 0x60000;
    constexpr uint64_t page = 0x4000;
    auto engine = cpu::unicorn();
    engine->map(descriptor, page, 6);
    engine->map(dcb, page, 6);
    engine->map(table, page, 6);
    engine->map(source, page, 6);
    engine->protect_data(dcb, page, 6);
    engine->protect_data(table, page, 6);

    const std::array<uint64_t, 7> buffer{dcb + 0x100, dcb + page, dcb + 0x100,
                                         dcb + page, 0, 0, 0};
    engine->write(dcb, std::bit_cast<std::array<uint8_t, sizeof(buffer)>>(buffer));
    const std::array<uint64_t, 2> values{0x1111222233334444ull, 0x5555666677778888ull};
    engine->write(source, std::bit_cast<std::array<uint8_t, sizeof(values)>>(values));

    DynamicAgcState state;
    const cpu::Registers start{.rdi = dcb, .rsi = table, .rdx = 0};
    auto& list = state.indirect(*engine, start, Header);
    require(list.count == 0 && list.capacity == 512 && list.table == table && list.packet == dcb + 0x100,
            "dynamic indirect state");

    const cpu::Registers copy{.rdi = table, .rsi = source, .rdx = sizeof(values)};
    const cpu::Registers ordinary{.rdi = 0x70000, .rsi = source, .rdx = sizeof(values)};
    require(!state.copy(*engine, ordinary), "ordinary shared memcpy claimed");
    require(state.copy(*engine, copy), "dynamic shared copy not claimed");
    require(state.lookup(list.packet, Header)->pending == 2, "dynamic pending state");

    const cpu::Registers wrong_add{.rdi = list.packet, .rsi = 1};
    bool rejected_add = false;
    try {
        state.add(*engine, wrong_add, Header);
    } catch (const std::runtime_error& error) {
        rejected_add = std::string_view(error.what()) == "dynamic_agc_invalid_add";
    }
    require(rejected_add, "dynamic wrong count accepted");

    const cpu::Registers add{.rdi = list.packet, .rsi = 2};
    state.add(*engine, add, Header);
    require(state.lookup(list.packet, Header)->count == 2 &&
                !state.lookup(list.packet, Header)->pending,
            "dynamic add state");

    std::array<uint8_t, sizeof(values)> copied{};
    require(engine->memory().read(table, copied) == cpu::CopyResult::ok &&
                copied == std::bit_cast<decltype(copied)>(values),
            "dynamic guest copy");

    DynamicAgcState nonzero;
    auto& nonzero_list = nonzero.indirect(*engine, cpu::Registers{.rdi = dcb, .rsi = table, .rdx = 2}, Header);
    auto& addressed = nonzero.address(*engine,
                                      cpu::Registers{.rdi = nonzero_list.packet, .rsi = table + 0x100}, Header);
    require(addressed.count == 2 && addressed.table == table + 0x100,
            "dynamic address changed published count");
    const auto last_entry = table + page - 8;
    bool rejected_short_table = false;
    try {
        nonzero.address(*engine, cpu::Registers{.rdi = addressed.packet, .rsi = last_entry}, Header);
    } catch (const std::runtime_error& error) {
        rejected_short_table = std::string_view(error.what()) == "dynamic_agc_invalid_table";
    }
    require(rejected_short_table && addressed.table == table + 0x100,
            "dynamic address accepted a table crossing into a non-GPU mapping");
    const auto short_table = last_entry - 8;
    nonzero.address(*engine, cpu::Registers{.rdi = addressed.packet, .rsi = short_table}, Header);
    require(addressed.capacity == 2 && addressed.count == 2 && addressed.table == short_table,
            "dynamic address lost a short readable prefix");
    if constexpr (Header == indirect::cx) {
        require(agc_cx_address(*engine, cpu::Registers{.rdi = nonzero_list.packet, .rsi = table + 0x100}) == 0,
                "dynamic address ABI return");
        require(agc_cx_add(*engine, cpu::Registers{.rdi = nonzero_list.packet, .rsi = 0}) == 0,
                "dynamic add ABI return");
    }

    DynamicAgcState suffix;
    auto& old = suffix.adopt(Header, list.packet, dcb, table, 2, 512);
    (void)old;
    auto& fresh = suffix.indirect(*engine, cpu::Registers{.rdi = dcb, .rsi = table + sizeof(values), .rdx = 0}, Header);
    const auto fresh_packet = fresh.packet;
    require(suffix.copy(*engine, cpu::Registers{.rdi = table + sizeof(values), .rsi = source, .rdx = sizeof(values)}),
            "dynamic fresh suffix shadowed by drawn prefix");
    suffix.reset();
    require(!suffix.lookup(fresh_packet, Header), "dynamic reset retained stale list");

    state.mark_drawn(list.packet, Header);
    bool rejected = false;
    try {
        state.copy(*engine, cpu::Registers{.rdi = table + sizeof(values), .rsi = source, .rdx = sizeof(values)});
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "dynamic_agc_invalid_copy";
    }
    require(rejected, "dynamic post-draw copy accepted");
}
}

int main() {
    exercise_dynamic_lists<indirect::cx>();
    exercise_dynamic_lists<indirect::sh>();
    exercise_dynamic_lists<indirect::uc>();
}
