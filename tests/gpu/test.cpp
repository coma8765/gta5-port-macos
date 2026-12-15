#include "gpu/commands.hpp"

#include <array>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

void check(bool test) {
    if (!test) throw std::runtime_error("GPU miniature mismatch");
}

void rejects(auto operation, std::string_view reason, std::size_t offset,
             Address address = 0, std::size_t bytes = 0) {
    try {
        operation();
    } catch (const Error& e) {
        check(reason == e.reason && offset == e.offset && address == e.address && bytes == e.bytes);
        return;
    }
    throw std::runtime_error("malformed input accepted");
}

void test_fragment_gain() {
    // Original V_MOV_B32 v0, literal. Check the result before rasterization.
    std::array<Word, 3> words{0x7e0002ff, 0x3f800000, 0xffffffff};
    auto code = std::span(words).first(2);
    auto translate = [&]{ return fragment_gain(code); };
    check(translate() == 1.0f);
    words[1] = 0x3f000000;
    check(translate() == 0.5f);
    words[1] = 0;
    check(translate() == 0.0f);
    rejects([&]{ fragment_gain({}); }, "truncated_shader", 0);
    rejects([&]{ fragment_gain(code.first(1)); }, "truncated_shader", 0);
    rejects([&]{ fragment_gain(words); }, "unsupported_shader", 2);
    for (Word invalid : {0xbf800000u, 0x3f800001u, 0x7f800000u, 0x7fc00000u}) {
        words[1] = invalid;
        rejects(translate, "invalid_gain", 1);
    }
    words[1] = 0x3f800000;
    words[0] = 0x7e0202ff; // v1
    rejects(translate, "unsupported_destination", 0);
    words[0] = 0x7e0004ff; // different opcode
    rejects(translate, "unsupported_shader", 0);
    words[0] = 0x7e0002fe; // non-literal source
    rejects(translate, "unsupported_shader", 0);
}

void test_synthetic_registers() {
    constexpr Address base = 0x100000080;
    std::array<uint8_t, 16> pixels{11, 12, 13, 14};
    Snapshot texture[]{{base, pixels}};
    Word words[]{
        0xc0027600, 3, 1, 1,          // high address and format
        0xc0037600, 0, 42, 0, 0x90,   // initial binding is never consumed
        0xc0027600, 1, 1, 0x80,       // update blend and low address
        0xc0012d00, 3, 2,
        0xc0064900, 9, 0, 0, 0, 0, 0, 0
    };
    auto decode = [&]{ return decode_triangle({words, texture}); };
    auto draw = decode();
    check(draw.texture_address == base && draw.texture == pixels && draw.source_over &&
          draw.clear_rgba == 42 && draw.fence == 9 && draw.fence_offset == 16);
    rejects([&]{ decode_triangle({std::span(words).subspan(4), texture}); },
            "incomplete_state", 9);
    words[16] = 0xc0067600;
    rejects(decode, "unsupported_operation", 16);
    words[16] = 0xc0064900;
    words[17] = 0;
    rejects(decode, "unsupported_fence", 16);
    words[12] = 0x90;
    rejects(decode, "missing_range", 9, base + 16, 16);
    words[9] |= 1;
    rejects(decode, "unsupported_operation", 9);
    words[7] = 2;
    rejects(decode, "unsupported_state", 4);
    words[1] = 4; // write extends beyond the synthetic register block
    rejects(decode, "unsupported_state", 0);
}

void test_indirect_tables() {
    constexpr Address base = 0x100000080;
    std::array<uint8_t, 16> bytes{1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 10};
    Snapshot memory[]{{base, std::span(bytes).first(6)}, {base + 6, std::span(bytes).subspan(6)}};
    for (Word header : {0xc0039f00u, 0xc0036300u, 0xc0036400u}) {
        Word words[]{header, 0x80, 1, 0x80000000, 2};
        auto read = [&] { return inspect({words, memory}); };
        const auto stream = read();
        check(stream.size() == 1 && stream[0].address == base &&
              stream[0].pairs == std::vector<Word>{0x04030201, 0x08070605, 9, 10});
        rejects([&] { decode_triangle({words, memory}); }, "unsupported_operation", 0);
        rejects([&] { inspect({words, {}}); }, "missing_range", 0, base, 16);
        words[0] |= 1;
        rejects(read, "unsupported_table", 0);
        words[0] = header;
        words[1]++;
        rejects(read, "unsupported_table", 0);
        words[1]--;
        words[3] = 0;
        rejects(read, "unsupported_table", 0);
        words[3] = 0x80000000;
        words[4] = 0x4000;
        rejects(read, "unsupported_table", 0);
    }

    // Missing C1 CX and SH data must not hide missing UC bytes.
    Word words[]{0xc0039f00, 0, 2, 0x80000000, 1,
                 0xc0036300, 8, 2, 0x80000000, 1,
                 0xc0036400, 0x80, 1, 0x80000000, 1};
    const auto c1 = RegisterTables::c1_uc_only;
    const auto stream = inspect({words, memory}, c1);
    check(stream[0].pairs.empty() && stream[1].pairs.empty() && stream[2].pairs.size() == 2);
    rejects([&] { inspect({words, {}}, c1); }, "missing_range", 10, base, 8);
    rejects([&] { inspect({words, memory}); }, "missing_range", 0, 0x200000000, 8);

    // Aliased references still consume the shared expansion budget.
    std::vector<uint8_t> large(8 * 0x3fff);
    Snapshot shared[]{{base, large}};
    for (auto offset : {0, 5, 10}) {
        words[offset + 1] = 0x80;
        words[offset + 2] = 1;
        words[offset + 4] = 0x3fff;
    }
    rejects([&] { inspect({words, shared}); }, "table_limit", 10);
}

void test_command_events() {
    constexpr Address base = 0x100000080;
    std::array<uint8_t, 8> table{8, 0, 0, 0, 0x44};
    Snapshot memory[]{{base, table}};
    Word words[]{
        0xc0027600, 8, 0x11, 0x22,
        0xc0012d00, 3, 2,
        0xc0036300, 0x80, 1, 0x80000000, 1,
        0xc0012d00, 3, 2
    };
    CommandReducer queue;
    rejects([&]{ queue.reduce({words, {}}); }, "missing_range", 7, base, 8);
    const auto events = queue.reduce({words, memory});
    check(events.size() == 2);
    check(events[0].kind == CommandKind::draw && events[0].offset == 4 && events[0].count == 3);
    check(events[1].kind == CommandKind::draw && events[1].offset == 12 && events[1].count == 3);
    // Reverse the order, then clobber both borrowed inputs.
    Word reverse[]{0xc0036300, 0x80, 1, 0x80000000, 1,
                   0xc0017600, 8, 0x11, 0xc0012d00, 3, 2};
    const auto reversed = queue.reduce({reverse, memory});
    table.fill(0);
    for (auto& word : words) word = 0;
    check(events[0].get(0x2c08) == 0x11 && events[0].require(0x2c09) == 0x22);
    check(events[1].get(0x2c08) == 0x44 && events[1].get(0x2c09) == 0x22);
    check(reversed.size() == 1 && reversed[0].get(0x2c08) == 0x11 &&
          reversed[0].get(0x2c09) == 0x22);

    Word repeat[]{0xc0017600, 8, 0x11, 0xc0012d00, 3, 2,
                  0xc0017600, 8, 0x11, 0xc0031500, 42, 1, 1, 0x41};
    const auto same = queue.reduce({repeat, {}});
    check(same.size() == 2 && same[0].state == reversed[0].state && same[1].state == same[0].state);
    check(same[1].kind == CommandKind::dispatch && same[1].offset == 9 && same[1].count == 42);
    queue.reset();
    const auto after = queue.reduce({repeat, {}});
    check(after.size() == 2 && !after[0].get(0x2c09) && same[0].get(0x2c09) == 0x22);
    rejects([&]{ after[0].require(0x2c09); }, "missing_register", 3, 0x2c09);
}

void test_banks() {
    std::array<uint8_t, 16> table{8, 0, 0, 0, 0x44, 0, 0, 0, 8, 0, 0, 0, 0x55};
    Snapshot memory[]{{0x80, table}};
    Word setup[]{0xc0039f00, 0x80, 0, 0x80000000, 2,
                 0xc0036400, 0x80, 0, 0x80000000, 1,
                 0xc0017600, 8, 0};
    CommandReducer queue;
    check(queue.reduce({setup, memory}).empty());
    Word draw[]{0xc0012d00, 3, 2};
    const auto events = queue.reduce({draw, {}});
    check(events.size() == 1 && events[0].get(0x2c08) == 0 && !events[0].get(0x2c09));
    check(events[0].get(0xa008) == 0x55 && events[0].get(0xc008) == 0x44);
    check(!events[0].get(8) && !events[0].get(UINT32_MAX));
    table[1] = 4;
    rejects([&]{ queue.reduce({setup, memory}); }, "unsupported_register", 0);
}

void test_draw_counts() {
    // Same packet as the observed AGC DrawIndexAuto adapter. The generated
    // three-vertex workloads still use the strict, unordered entry point.
    Word words[]{0xc0012d00, 3, 2, 0xc0012d00, 6, 2};
    CommandReducer queue;
    auto ordered = [&]{ return queue.reduce_ordered({words, {}}, 0x1000); };
    const auto events = ordered();
    check(events.size() == 2);
    check(std::get<CommandEvent>(events.front()).count == 3);
    const auto& draw = std::get<CommandEvent>(events.back());
    check(draw.kind == CommandKind::draw && draw.offset == 3 && draw.count == 6);
    rejects([&]{ queue.reduce({words, {}}); }, "unsupported_draw", 3);
    words[5] = 1;
    rejects(ordered, "unsupported_draw", 3);
    words[5] = 2;
    words[4] = 24;
    check(std::get<CommandEvent>(ordered().back()).count == 24);
    rejects([&]{ queue.reduce({words, {}}); }, "unsupported_draw", 3);
    words[5] = 1;
    rejects(ordered, "unsupported_draw", 3);
    words[5] = 2;
    for (Word count : {0u, 1u, 2u, 4u, 5u, 7u, 9u, 23u, 25u, 76800u, UINT32_MAX}) {
        words[4] = count;
        rejects(ordered, "unsupported_draw", 3);
    }
}

void test_stream_base() {
    // The UC table at 0x80 commits the first vertex before DRAW_INDEX_AUTO.
    // A later table resets it, without changing the earlier draw event.
    std::array<uint8_t, 16> pairs{0x4a, 2, 0, 0, 24, 0, 0, 0, 0x4a, 2};
    Snapshot memory[]{{0x80, pairs}};
    Word words[]{0xc0012d00, 24, 2,
                 0xc0036400, 0x80, 0, 0x80000000, 1,
                 0xc0012d00, 12, 2,
                 0xc0036400, 0x88, 0, 0x80000000, 1,
                 0xc0012d00, 6, 2};
    CommandReducer queue;
    auto sequence = [&]{ return queue.reduce_ordered({words, memory}, 0x1000); };
    const auto events = sequence();
    check(events.size() == 3 && !std::get<CommandEvent>(events[0]).get(0xc24a));
    const auto& tail = std::get<CommandEvent>(events[1]);
    check(tail.offset == 8 && tail.count == 12 && tail.require(0xc24a) == 24 && tail.first_vertex() == 24);
    check(std::get<CommandEvent>(events[2]).get(0xc24a) == 0);

    Word draw[]{0xc0012d00, 12, 2};
    auto ordered = [&]{ return queue.reduce_ordered({draw, {}}, 0x1000); };
    rejects(ordered, "unsupported_draw", 0); // explicit zero
    queue.reset();
    rejects(ordered, "unsupported_draw", 0); // missing base
    for (Word first : {1, 23, 25, 255}) {
        pairs[4] = first;
        rejects(sequence, "unsupported_draw", 8);
    }
    pairs[4] = 24;
    pairs[0] = 0x8a;
    pairs[1] = 1;
    rejects(sequence, "unsupported_draw", 8); // Fixture-only offset 0x18a.
    pairs[0] = 0x4a;
    pairs[1] = 2;
    words[3] = 0xc0039f00; // same offset in CX must not authorize UC
    rejects(sequence, "unsupported_draw", 8);
    words[3] = 0xc0036400;
    const auto setup = std::span(words).subspan(3, 5);
    check(queue.reduce_ordered({setup, memory}, 0x1000).empty());
    check(std::get<CommandEvent>(ordered().front()).require(0xc24a) == 24);
    for (Word count : {3, 6, 24}) {
        draw[1] = count;
        rejects(ordered, "unsupported_draw", 0);
        rejects([&]{ queue.reduce({draw, {}}); }, "unsupported_draw", 0);
    }
    // Failed writes and draws never commit their updated register file.
    draw[1] = 12;
    pairs[4] = 23;
    auto invalid = std::span(words).subspan(3, 8);
    rejects([&]{ queue.reduce_ordered({invalid, memory}, 0x1000); }, "unsupported_draw", 5);
    check(std::get<CommandEvent>(ordered().front()).require(0xc24a) == 24);
}

void test_reduction_failure() {
    CommandReducer queue([](Word reg) { return reg == 0x2c08; });
    Word bad[]{0xc0017600, 8, 0x11, 0xc0012d00, 3, 2, 0xc001ff00, 3, 2};
    check(inspect({bad, {}}).size() == 3);
    auto reduce = [&]{ return queue.reduce({bad, {}}); };
    rejects(reduce, "unsupported_operation", 6);
    bad[6] = 0xc0017600;
    rejects(reduce, "unsupported_register", 6);
    bad[6] = 0xc0012d01;
    rejects(reduce, "unsupported_operation", 6);
    bad[6] = 0xc0012d00;
    bad[8] = 1;
    rejects(reduce, "unsupported_draw", 6);
    Word dispatch[]{0xc0031500, 1, 1, 1, 0x41};
    auto submit = [&]{ return queue.reduce({dispatch, {}}); };
    for (auto& field : std::span(dispatch).subspan(1)) {
        const auto valid = field;
        field = 0;
        rejects(submit, "unsupported_dispatch", 0);
        field = valid;
    }
    const auto events = submit();
    check(events.size() == 1 && !events[0].get(0x2c08));
    dispatch[0] = 0xc0021500;
    rejects([&]{ queue.reduce({std::span(dispatch).first(4), {}}); }, "unsupported_dispatch", 0);
}

int main() {
    test_command_events();
    test_banks();
    test_draw_counts();
    test_stream_base();
    test_reduction_failure();
    test_indirect_tables();
    test_synthetic_registers();
    test_fragment_gain();
    std::array<Word, 10> words{0xc0001000, 9, 0xc0036400, 0x80, 1, 0x80000000, 1,
                               0xc0012d00, 17, 2};
    constexpr Address base = 0x100000080;
    std::array<uint8_t, 8> bytes{0x99, 0, 0, 0, 0xab, 0, 0, 0xff};
    Snapshot memory[]{{base+4, std::span(bytes).last(4)}, {base, std::span(bytes).first(4)}};
    auto decode = [&]{ return inspect({words, memory}); };
    const auto stream = decode();
    check(stream.size() == 3 && stream[2].offset == 7 && stream[2].opcode == 0x2d &&
          stream[2].payload[0] == 17);
    check(stream[1].pairs == std::vector<Word>{0x99, 0xff0000ab});
    rejects([&]{ inspect({words, {}}); }, "missing_range", 2, base, 8);
    memory[0].address = base+5;
    rejects(decode, "missing_range", 2, base+4, 4);
    memory[0].address = base+3;
    rejects(decode, "overlapping_snapshot", 0, base+3);
    memory[0].address = UINT64_MAX;
    rejects(decode, "range_overflow", 0, UINT64_MAX, 4);
    memory[0].address = base+4;
    words[4] = 0xffffffff;
    words[3] = 0xfffffffc;
    rejects(decode, "range_overflow", 2, 0xfffffffffffffffc, 8);
    words[6] = 0;
    rejects(decode, "unsupported_table", 2);
    rejects([&]{ inspect({std::span(words).first(9), {}}); }, "truncated_packet", 7);
    words[0] = 0x80000000;
    rejects(decode, "expected_type3", 0);

    std::array<uint8_t, 16> pixels{};
    Snapshot texture[]{{base, pixels}};
    Word commands[]{0xc0057600, 0, 42, 1, 0x80, 1, 1, 0xc0012d00, 3, 2,
                    0xc0064900, 7, 0, 0, 0, 0, 0, 0};
    auto triangle = [&]{ return decode_triangle({commands, texture}); };
    auto state = triangle();
    check(state.clear_rgba == 42 && state.count == 3 && state.source_over && state.fence == 7);
    rejects([&]{ decode_triangle({commands, {}}); }, "missing_range", 0, base, 16);
    rejects([&]{ decode_triangle({std::span(commands).first(10), texture}); },
            "incomplete_triangle", 10);
    commands[3] = 0;
    check(!triangle().source_over);
    commands[11] = 0;
    rejects(triangle, "unsupported_fence", 10);
    commands[8] = 4;
    rejects(triangle, "unsupported_draw", 7);
    commands[7] = 0xc001ff00;
    rejects(triangle, "unsupported_operation", 7);
    commands[6] = 2;
    rejects(triangle, "unsupported_state", 0);
    commands[1] = 0x3ff;
    rejects(triangle, "unsupported_sh_range", 0);
    std::array<Word, 2> shader{0x7e1002ff, 19};
    check(literal_move(shader).vdst == 8 && literal_move(shader).literal == 19);
    rejects([&]{ literal_move(std::span(shader).first(1)); }, "truncated_shader", 0);
    shader[0] ^= 1;
    rejects([&]{ literal_move(shader); }, "unsupported_shader", 0);
}
