#include "gpu/indexed_packet.hpp"
#include "gpu/indexed_queue.hpp"
#include "gpu/shader/graphics_users.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed packet mismatch");
}

constexpr auto packet(Address base, Word type, Word capacity, Word first, Word count) {
    return std::array<Word,15>{0xc0002f00, 1, 0xc0012600, Word(base), Word(base >> 32),
                               0xc0001300, capacity, 0xc0017a00, 0x20000243, type,
                               0xc0033500, count, first, count, 0};
}

void selected_indices() {
    constexpr std::array<uint8_t,9> bytes{0, 0x34,0x12,0x78,0x56, 0xfe,0xff,0xff,0xff};
    const auto raw = std::span(bytes).subspan(1);
    check(effective_indices(raw.first(2), 1, 7) == std::vector<Word>{0x3b, 0x19});
    check(effective_indices(raw, 2, 1) == std::vector<Word>{0x1235, 0x5679, 0xffff, 0x10000});
    check(effective_indices(raw, 4, 1) == std::vector<Word>{0x56781235, UINT32_MAX});
    auto reject = [](std::span<const uint8_t> data, Word width, Word base, std::string_view why) {
        try { (void)effective_indices(data, width, base); }
        catch (const Error& error) { check(why == error.reason); return; }
        throw std::runtime_error("accepted invalid indices");
    };
    for (auto width : {0u, 3u, 8u}) reject(raw, width, 0, "invalid_index_width");
    reject({}, 1, 0, "invalid_index_extent");
    reject(raw.first(3), 2, 0, "invalid_index_extent");
    reject(raw.first(6), 4, 0, "invalid_index_extent");
    reject(raw, 4, 2, "index_overflow");
    reject(raw, 2, UINT32_MAX - 0xfffe, "index_overflow");
    reject(raw, 1, UINT32_MAX - 0xfe, "index_overflow");
    const std::vector<uint8_t> too_many(generic_vertex_budget + 1);
    reject(too_many, 1, 0, "index_limit");
}

void graphics_user_banks() {
    auto draw = [](std::vector<Word> words) {
        constexpr auto indices = packet(0x200000, 0x400, 6, 0, 6);
        words.insert(words.end(), indices.begin(), indices.end());
        const auto queue = CommandReducer{}.reduce_indexed({words, {}}, 0x100000);
        return std::get<IndexedDrawStep>(queue.steps.at(0));
    };
    // Both stages coexist. A present zero is a value and surplus words
    // after the count must not be consumed.
    const auto step = draw({0xc0047600, 0x8b, 0x30004, 0, 42, 77,
                            0xc0037600, 0x0b, 2, UINT32_MAX, 5});
    const auto vertex = graphics_users(step, true);
    const auto pixel = graphics_users(step, false);
    check(vertex.first_sgpr == 8 && vertex.words == std::vector<Word>{0,42});
    check(pixel.first_sgpr == 0 && pixel.words == std::vector<Word>{UINT32_MAX});
    check(graphics_users(draw({0xc0017600, 0x0b, 0}), false).words.empty());

    std::vector<Word> full{0xc0217600, 0x0b, 1u << 27};
    for (Word i = 0; i < 32; ++i) full.push_back(i + 100);
    const auto all = graphics_users(draw(full), false);
    check(all.words.size() == 32 && std::equal(all.words.begin(), all.words.end(), full.begin()+3));

    auto reject = [&](std::vector<Word> words, bool primitive, std::string_view reason, Word reg) {
        const auto bad = draw(words);
        try { (void)graphics_users(bad, primitive); }
        catch (const Error& e) {
            check(e.reason == reason && e.offset == words.size()+10 && e.address == reg);
            return;
        }
        throw std::runtime_error("accepted invalid stage users");
    };
    reject({0xc0017600, 0x4b, 0}, true, "missing_stage_user_count", 0x2c8b);
    reject({0xc0017600, 0x0b, 0x08000002}, false, "stage_user_count_overflow", 0x2c0b);
    reject({0xc0017600, 0x8b, 0x10000000}, true, "shared_vgpr_not_supported", 0x2c8b);
    reject({0xc0027600, 0x0b, 6, 9, 0xc0017600, 0x0e, 5}, false, "missing_stage_user_word", 0x2c0d);
    reject({0xc0017600, 0x8b, 2, 0xc0017600, 0x0c, 9}, true, "missing_stage_user_word", 0x2c8c);
}

void indexed_queue() {
    constexpr Address commands = 0x100000;
    const auto small = packet(0x200000, 0x400, 9, 3, 6);
    const auto large = packet(0x300000, 0x401, 12, 6, 6);
    std::vector<Word> words{0xc0017600, 0xc, 11};
    words.insert(words.end(), small.begin(), small.end());
    words.insert(words.end(), {0xc0004600, 0x407, 0xc0017600, 0xc, 22,
                               0xc0031500, 7, 5, 1, 0x41, 0xc0017600, 0xc, 33});
    words.insert(words.end(), large.begin(), large.end());

    CommandReducer reducer;
    const auto queue = reducer.reduce_indexed({words, {}}, commands);
    check(queue.steps.size() == 4);
    const auto& first = std::get<IndexedDrawStep>(queue.steps[0]);
    const auto& sync = std::get<SyncStep>(queue.steps[1]);
    const auto& grid = std::get<GridStep>(queue.steps[2]);
    const auto& last = std::get<IndexedDrawStep>(queue.steps[3]);
    auto value = [](const auto& state) {
        return register_value(state, 0x2c0c);
    };
    check(first.indices.draw_offset == 13 && first.indices.width == 2 && value(first.registers) == 11);
    check(sync.kind == SyncStep::event && sync.offset == 18 && sync.value == 0x407);
    check(grid.offset == 23 && grid.x == 7 && grid.y == 5 && grid.z == 1 &&
          grid.control == 0x41 && value(grid.registers) == 22);
    check(last.indices.draw_offset == 41 && last.indices.width == 4 && value(last.registers) == 33);

    check(register_value(first.registers, 0xc243) == 0x400 &&
          register_value(last.registers, 0xc243) == 0x401);
    auto multi = small;
    multi[1] = 128;
    CommandReducer instanced;
    const auto expanded = instanced.reduce_indexed({multi, {}}, commands);
    const auto packet_info = std::get<IndexedDrawStep>(expanded.steps.front()).indices;
    check(packet_info.instances == 128 && packet_info.count == first.indices.count &&
          packet_info.bytes == first.indices.bytes);
    const auto saved = reducer.register_state();
    for (Word instances : {UINT32_MAX, Word(generic_vertex_budget / packet_info.count)}) {
        multi[1] = instances;
        std::vector<Word> pair(multi.begin(), multi.end());
        pair.insert(pair.end(), multi.begin(), multi.end());
        bool limited = false;
        try { (void)reducer.reduce_indexed({pair, {}}, commands); }
        catch (const Error& e) { limited = std::string_view(e.reason) == "index_limit"; }
        check(limited && reducer.register_state() == saved);
    }
    auto reject = [&](std::initializer_list<Word> tail) {
        std::vector<Word> bad{0xc0017600, 0xc, 99};
        bad.insert(bad.end(), small.begin(), small.end());
        bad.insert(bad.end(), tail);
        bool failed = false;
        try { (void)reducer.reduce_indexed({bad, {}}, commands); }
        catch (const Error&) { failed = true; }
        check(failed && reducer.register_state() == saved && value(saved) == 33);
    };
    reject({0xc0031500, 7, 0, 1, 0x41});
    reject({0xc0031500, 7, 5, 1});
    reject({0xc0002f00, 1, 0xc0012600, 0x400000, 0});
    reject({0xc004105c, 1, 0, 1, 0, 0});
    reject({0xc0064900, 0x528, 0x42000000, 0x500000, 0, 1, 0, 0, 0xc0004600, 0x407});

    const std::array<Word,5> indirect{0xc0036300, Word(commands), Word(commands >> 32), 0x80000000, 1};
    const std::array<uint8_t,8> pair{12,0,0,0, 42,0,0,0};
    const std::array<Snapshot,1> snapshots{{{commands, pair}}};
    auto reject_address = [&](Address at, std::string_view expected) {
        try { (void)reducer.reduce_indexed({indirect, snapshots}, at); }
        catch (const Error& e) {
            check(expected == e.reason && reducer.register_state() == saved);
            return;
        }
        throw std::runtime_error("accepted invalid command range");
    };
    reject_address(0, "invalid_command_range");
    reject_address(commands, "sync_table_alias");
    (void)reducer.reduce_indexed({indirect, snapshots}, commands + 64);
    check(value(reducer.register_state()) == 42 && value(last.registers) == 33);

    const auto next = reducer.reduce_indexed({large, {}}, commands);
    check(value(std::get<IndexedDrawStep>(next.steps.at(0)).registers) == 42 &&
          value(first.registers) == 11 && value(grid.registers) == 22);
}
}

int main() {
    selected_indices();
    graphics_user_banks();
    indexed_queue();
    constexpr Address limit = Address{1} << 48;
    std::array<Word,33> stream{};
    const auto small = packet(0x1234fffffffe, 0x400, 9, 3, 6);
    const auto large = packet(0x2234fffffffc, 0x401, 8, 2, 4);
    std::copy(small.begin(), small.end(), stream.begin()+2);
    std::copy(large.begin(), large.end(), stream.begin()+17);
    const auto a = decode_indexed_packet(stream, 2);
    check(a && a->draw_offset == 12 && a->next_offset == 17 && a->base == 0x1234fffffffe &&
          a->address == 0x123500000004 && a->width == 2 && a->bytes == 12 &&
          a->capacity == 9 && a->first == 3 && a->count == 6);
    const auto b = decode_indexed_packet(stream, a->next_offset);
    check(b && b->draw_offset == 27 && b->next_offset == 32 && b->base == 0x2234fffffffc &&
          b->address == 0x223500000004 && b->width == 4 && b->bytes == 16 &&
          b->capacity == 8 && b->first == 2 && b->count == 4);
    check(!decode_indexed_packet(stream, b->next_offset) && !decode_indexed_packet(stream, SIZE_MAX));
    for (std::size_t n = 0; n < small.size(); ++n)
        check(!decode_indexed_packet(std::span(stream).first(2+n), 2));

    for (auto i : {0,1,2,5,7,8,10,11,14}) {
        auto bad = small;
        bad[i] ^= 1;
        check(!decode_indexed_packet(bad));
    }
    for (Word type : {0u, 1u, 0x402u, 0x404u, 0x1401u})
        check(!decode_indexed_packet(packet(4096, type, 8, 2, 6)));
    for (Word width : {2u, 4u}) {
        const Word type = width == 2 ? 0x400 : 0x401;
        check(!decode_indexed_packet(packet(0, type, 8, 0, 1)));
        check(!decode_indexed_packet(packet(4096 + width/2, type, 8, 0, 1)));
        check(!decode_indexed_packet(packet(limit, type, 1, 0, 1)));
        check(!decode_indexed_packet(packet(UINT64_MAX - width + 1, type, 1, 0, 1)));
        // The selected element fits but the declared allocation does not.
        check(!decode_indexed_packet(packet(limit - width, type, 2, 0, 1)));
        check(!decode_indexed_packet(packet(4096, type, 8, 0, 0)));
        check(!decode_indexed_packet(packet(4096, type, 0, 0, 1)));
        check(!decode_indexed_packet(packet(4096, type, 8, 3, 6)));
        check(!decode_indexed_packet(packet(4096, type, 8, UINT32_MAX, 2)));
        check(!decode_indexed_packet(packet(4096, type, UINT32_MAX, 1, UINT32_MAX)));
        const auto bytes = uint64_t(UINT32_MAX) * width;
        const auto full = decode_indexed_packet(packet(limit - bytes, type, UINT32_MAX, 0, UINT32_MAX));
        check(full && full->bytes == bytes && full->address + full->bytes == limit);
        const auto last = decode_indexed_packet(packet(limit - bytes, type, UINT32_MAX, UINT32_MAX-1, 1));
        check(last && last->address == limit - width && last->bytes == width);
    }
}
