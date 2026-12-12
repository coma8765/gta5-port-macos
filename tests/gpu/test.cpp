#include "decode.hpp"

#include <array>
#include <stdexcept>
#include <string_view>

using namespace gpu;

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
    const auto stream = packets(words);
    check(stream.size() == 3 && stream[2].offset == 7 && stream[2].opcode == 0x2d &&
          stream[2].payload[0] == 17);
    const auto& p = stream[1];
    constexpr Address base = 0x100000080;
    Snapshot memory{{base, 0x99}, {base + 4, 0xab}};
    check(lookup(p, memory).pairs == std::vector<Word>{0x99, 0xab});
    rejects([&]{ lookup(p, {}); }, "missing_range", 2, base, 8);
    memory.erase(base + 4);
    rejects([&]{ lookup(p, memory); }, "missing_range", 2, base + 4, 4);
    words[4] = 0xffffffff;
    words[3] = 0xfffffffc;
    rejects([&]{ lookup(p, memory); }, "range_overflow", 2, 0xfffffffffffffffc, 8);
    words[6] = 0;
    rejects([&]{ lookup(p, memory); }, "unsupported_table", 2);
    rejects([&]{ packets(std::span(words).first(9)); }, "truncated_packet", 7);
    words[0] = 0x80000000;
    rejects([&]{ packets(words); }, "expected_type3", 0);
    std::array<Word, 2> shader{0x7e1002ff, 19};
    check(literal_move(shader).vdst == 8 && literal_move(shader).literal == 19);
    rejects([&]{ literal_move(std::span(shader).first(1)); }, "truncated_shader", 0);
    shader[0] ^= 1;
    rejects([&]{ literal_move(shader); }, "unsupported_shader", 0);
}
