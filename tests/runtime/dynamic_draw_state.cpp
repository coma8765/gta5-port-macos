#include "runtime/agc_dynamic.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string>

using namespace ps5;
using namespace ps5::runtime;

namespace {
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

struct Fixture {
    static constexpr uint64_t cpu_base = 0x100000;
    static constexpr uint64_t frame = cpu_base + 0x1810;
    static constexpr uint64_t descriptor = frame - 0x468;
    static constexpr uint64_t bottom = descriptor + 56;
    static constexpr uint64_t top = bottom + 0x400;
    static constexpr uint64_t gpu_base = 0x400000;
    static constexpr uint64_t gpu_top = gpu_base + 4 * 1024 * 1024;
    static constexpr uint64_t dcb = 0x20100;
    std::unique_ptr<cpu::Engine> engine = cpu::unicorn();
    std::array<uint64_t, 7> descriptor_state{bottom, top, bottom, top, 0x822bb0, 0, 0};
    Fixture() {
        engine->map(cpu_base, 16384, 6);
        engine->map(0x20000, 0x4000, 6);
        engine->map(0x30000, 0x4000, 6);
        engine->protect_data(0x20000, 0x4000, 6);
        engine->protect_data(0x30000, 0x4000, 6);
        engine->write(0x20100, std::bit_cast<std::array<uint8_t, 56>>(
            std::array<uint64_t, 7>{0x20100, 0x24000, 0x20200, 0x24000, 0, 0, 0}));
    }
};

void test_draw_transaction() {
    constexpr uint64_t dcb = 0x20000, table = 0x30000, source = 0x40000, page = 0x4000;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(table, page, 6);
    engine->map(source, page, 6);
    engine->protect_data(dcb, page, 6);
    engine->protect_data(table, page, 6);
    const auto header = std::array<uint64_t, 7>{dcb + 0x100, dcb + page, dcb + 0x100,
                                                 dcb + page, 0, 0, 0};
    engine->write(dcb, std::bit_cast<std::array<uint8_t, sizeof(header)>>(header));
    DynamicAgcState state;
    DynamicAgcList* list_ptr = nullptr;
    try { list_ptr = &state.indirect(*engine, {.rdi = dcb, .rsi = table, .rdx = 0}, indirect::cx); }
    catch (const std::runtime_error& error) { throw std::runtime_error(std::string("initial:") + error.what()); }
    auto& list = *list_ptr;
    auto successful = [](uint64_t count) {
        Fixture f;
        DynamicAgcState state;
        auto& list = state.indirect(*f.engine, {.rdi = Fixture::dcb, .rsi = 0x30000, .rdx = 0}, indirect::cx);
        std::array<uint8_t, 8> before{};
        require(f.engine->memory().read(Fixture::dcb + 16, before) == cpu::CopyResult::ok,
                "draw cursor read failed");
        bool bad_modifier = false;
        try { state.draw(*f.engine, {.rdi = Fixture::dcb, .rsi = count, .rdx = 1}); }
        catch (const std::runtime_error&) { bad_modifier = true; }
        require(bad_modifier, "draw accepted wrong modifier");
        std::array<uint8_t, 8> after{};
        require(f.engine->memory().read(Fixture::dcb + 16, after) == cpu::CopyResult::ok,
                "draw cursor read failed");
        require(before == after && !list.drawn, "rejected draw mutated state");
        const auto packet = state.draw(*f.engine, {.rdi = Fixture::dcb, .rsi = count,
                                                    .rdx = 0x40000000});
        require(packet == std::bit_cast<uint64_t>(after), "draw returned wrong packet");
        std::array<uint8_t, 12> bytes{};
        require(f.engine->memory().read(packet, bytes) == cpu::CopyResult::ok &&
                    std::bit_cast<std::array<uint32_t, 3>>(bytes) ==
                        std::array<uint32_t, 3>{0xc0012d00, uint32_t(count), 2},
                "draw packet mismatch");
        require(!list.drawn, "draw committed before guest return");
        state.commit_draw(Fixture::dcb);
        require(list.drawn, "draw commit missing after guest return");
    };
    successful(6);
    successful(12);
    bool overflow = false;
    try { state.draw(*engine, {.rdi = dcb, .rsi = UINT64_MAX, .rdx = 0x40000000}); }
    catch (const std::runtime_error&) { overflow = true; }
    require(overflow, "draw count overflow accepted");
    const auto packet = list.packet;
    std::array<uint8_t, 12> corrupt{};
    engine->write(packet, corrupt);
    bool changed = false;
    try { state.draw(*engine, {.rdi = dcb, .rsi = 6, .rdx = 0x40000000}); }
    catch (const std::runtime_error&) { changed = true; }
    require(changed, "corrupt live packet accepted");
    state.reset();
    engine->write(dcb, std::bit_cast<std::array<uint8_t, sizeof(header)>>(header));
    auto& pending = state.indirect(*engine, {.rdi = dcb, .rsi = table, .rdx = 0}, indirect::cx);
    const std::array<uint64_t, 1> value{1};
    engine->write(source, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    require(state.copy(*engine, {.rdi = table, .rsi = source, .rdx = 8}), "draw setup copy failed");
    bool rejected = false;
    try { state.draw(*engine, {.rdi = dcb, .rsi = 6, .rdx = 0x40000000}); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected && !pending.drawn, "pending draw mutated state");

    Fixture prefix;
    DynamicAgcState prefix_state;
    auto& prefix_list = prefix_state.indirect(*prefix.engine,
                                               {.rdi = Fixture::dcb, .rsi = 0x30000, .rdx = 0},
                                               indirect::cx);
    std::array<uint8_t, 8> prefix_cursor{};
    require(prefix.engine->memory().read(Fixture::dcb + 16, prefix_cursor) == cpu::CopyResult::ok,
            "prefix cursor read failed");
    prefix.engine->write(Fixture::dcb + 16,
                         std::bit_cast<std::array<uint8_t, 8>>(prefix_list.packet));
    std::array<uint8_t, 12> prefix_packet_before{};
    require(prefix.engine->memory().read(prefix_list.packet, prefix_packet_before) == cpu::CopyResult::ok,
            "prefix packet read failed");
    bool prefix_rejected = false;
    try { prefix_state.draw(*prefix.engine, {.rdi = Fixture::dcb, .rsi = 6, .rdx = 0x40000000}); }
    catch (const std::runtime_error&) { prefix_rejected = true; }
    std::array<uint8_t, 12> prefix_packet_after{};
    std::array<uint8_t, 8> prefix_cursor_after{};
    require(prefix.engine->memory().read(prefix_list.packet, prefix_packet_after) == cpu::CopyResult::ok &&
                prefix.engine->memory().read(Fixture::dcb + 16, prefix_cursor_after) == cpu::CopyResult::ok &&
                prefix_rejected && prefix_packet_after == prefix_packet_before &&
                prefix_cursor_after == std::bit_cast<std::array<uint8_t, 8>>(prefix_list.packet) &&
                !prefix_list.drawn,
            "draw packet outside committed prefix changed state");

    Fixture overlap;
    DynamicAgcState overlap_state;
    const auto table_at_draw = Fixture::dcb + 0x118;
    overlap.engine->write(Fixture::dcb + 16, std::bit_cast<std::array<uint8_t, 8>>(table_at_draw - 20));
    auto& overlapping = overlap_state.indirect(*overlap.engine,
                                                {.rdi = Fixture::dcb, .rsi = table_at_draw, .rdx = 1},
                                                indirect::cx);
    std::array<uint8_t, 8> table_before{};
    require(overlap.engine->memory().read(table_at_draw, table_before) == cpu::CopyResult::ok,
            "overlap table read failed");
    std::array<uint8_t, 8> cursor_before{};
    require(overlap.engine->memory().read(Fixture::dcb + 16, cursor_before) == cpu::CopyResult::ok,
            "overlap cursor read failed");
    bool table_rejected = false;
    try { overlap_state.draw(*overlap.engine, {.rdi = Fixture::dcb, .rsi = 6, .rdx = 0x40000000}); }
    catch (const std::runtime_error&) { table_rejected = true; }
    std::array<uint8_t, 8> cursor_after{};
    std::array<uint8_t, 8> table_after{};
    require(overlap.engine->memory().read(Fixture::dcb + 16, cursor_after) == cpu::CopyResult::ok &&
                overlap.engine->memory().read(table_at_draw, table_after) == cpu::CopyResult::ok &&
                table_rejected && cursor_after == cursor_before && table_after == table_before &&
                !overlapping.drawn,
            "draw table overlap changed state");
}
}

int main() { test_draw_transaction(); }
