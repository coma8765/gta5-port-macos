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

int main() {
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
