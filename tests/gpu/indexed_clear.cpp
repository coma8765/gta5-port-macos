#include "../../experiments/gpu/indexed_execution.hpp"
#include <bit>

using namespace ps5::gpu;
namespace {
constexpr Address header = 0x1000000, code = header + 0x2000;
constexpr Word constants = 0x2000000, target = 0x3000000;
constexpr std::size_t bytes = 128 * 256 * 4;
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed clear mismatch");
}

SubmissionCapture fixture() {
    SubmissionCapture c{};
    c.commands.address = 0x40000;
    c.commands.words = {
        0xc0067600, 0x204, 0, 0, 0, 8, 8, 1,
        0xc0027600, 0x20c, Word(code >> 8), 0,
        0xc0027600, 0x212, 0x402c0081, 0xb98,
        0xc00c7600, 0x240, target >> 8, 0xc3800000, 0x3fc01f, 0xd0000f2e, 0, 0x700000, 0, 0,
        constants, 0x100000, 1, 0x4dfac,
        0xc0031500, 16, 32, 1, 0x41
    };
    Resource h{header, std::vector<uint8_t>(320)};
    auto put = [&](std::size_t at, Word value) { std::memcpy(h.bytes.data()+at, &value, 4); };
    put(0, 0x34333231); put(4, 0x18); put(16, code); put(32, header+96);
    put(64, 320); put(68, 224); put(92, 2);
    put(96, 0x20c); put(100, code >> 8); put(104, 0x20d);
    c.resources.push_back(std::move(h));
    // 8x8 XY coordinates, scalar float4 load, image store and end.
    constexpr Word words[]{
        0xd7460004, 0x0401060c, 0xf4280404, 0xfa000000, 0xd7460005, 0x0405060d,
        0x7e0c020e, 0xbf8cc07f, 0x7e000210, 0x7e020211, 0x7e040212, 0x7e060213,
        0xf0200f28, 4, 0xbf810000
    };
    Resource shader{code, std::vector<uint8_t>(224)};
    std::memcpy(shader.bytes.data(), words, sizeof(words));
    c.resources.push_back(std::move(shader));
    return c;
}

void ordered_passes(bool before, bool after, bool wrong_size) {
    auto c = fixture();
    auto& words = c.commands.words;
    const auto grid_words = std::exchange(words, {});
    auto draw = [&] {
        words.insert(words.end(), {0xc0002f00, 1, 0xc0012600, 0x50000, 0, 0xc0001300, 6,
            0xc0017a00, 0x20000243, 0x400, 0xc0033500, 6, 0, 6, 0});
    };
    auto acquire = [&] {
        words.insert(words.end(), {0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103c0});
    };
    draw();
    if (before) acquire();
    const auto grid_offset = words.size() + grid_words.size() - 5;
    words.insert(words.end(), grid_words.begin(), grid_words.end());
    if (after) acquire();
    const auto second_offset = words.size() + 10;
    draw();
    c.resources.push_back({constants, std::vector<uint8_t>(16)});
    c.resources.push_back({target, std::vector<uint8_t>(bytes, 0xad)});
    const auto original = c;
    std::vector<Snapshot> initial;
    for (const auto& r : c.resources) initial.push_back({r.address, r.bytes});
    const auto queue = CommandReducer{}.reduce_indexed({words, initial}, c.commands.address);
    std::size_t calls = 0;
    // The first synthetic pass produces the float4 consumed by the real
    // grid. Reading the original zero constants would clear to transparent.
    const auto rgba = std::bit_cast<std::array<uint8_t,16>>(std::array<float,4>{1, 0.5f, 0, 1});
    auto render = [&](const IndexedDrawStep& step, std::span<const Snapshot> memory,
                      std::size_t ordinal) -> IndexedPassResult {
        check(ordinal == calls++);
        const auto pixels = resource_range(target, bytes, memory);
        if (!ordinal) {
            check(step.indices.draw_offset == 10 && pixels.front() == 0xad);
            return {{{constants, {rgba.begin(), rgba.end()}}}, 1, 1};
        }
        check(step.indices.draw_offset == second_offset);
        check(std::ranges::equal(resource_range(constants, 16, memory), rgba));
        constexpr std::array<uint8_t,4> bgra{0, 128, 255, 255};
        for (std::size_t i = 0; i < bytes; ++i) check(pixels[i] == bgra[i % 4]);
        Resource updated{target, {pixels.begin(), pixels.end()}};
        updated.bytes.front() = 91;
        if (wrong_size) updated.bytes.pop_back();
        return {{{std::move(updated)}}, 2, 2};
    };
    try {
        const auto result = execute_indexed_passes(c, queue, render);
        check(before && after && !wrong_size && calls == 2 && result.grids == 1);
        check(result.changed_pixels == std::vector<std::size_t>{1, 2} &&
              result.distinct_rgb == result.changed_pixels);
        check(result.writes.size() == 2 && result.writes[0].address == constants &&
              std::ranges::equal(result.writes[0].bytes, rgba));
        check(result.writes[1].address == target && result.writes[1].bytes.size() == bytes &&
              result.writes[1].bytes.front() == 91 && result.writes[1].bytes.back() == 255);
    } catch (const Error& e) {
        check(!before || !after || wrong_size);
        check(e.offset == (before ? second_offset : grid_offset));
        check(std::string_view(e.reason) == (wrong_size ? "indexed_write_extent_mismatch" :
                                                          "missing_indexed_acquire"));
        check(calls == (wrong_size ? 2u : 1u));
    }
    check(c == original);
}
}

int main() {
    for (bool label : {false, true}) {
        SubmissionCapture input{};
        input.commands.address = 0x40000;
        input.commands.words = {0xc0039f00,constants,0,0x80000000,1};
        input.resources.push_back({constants, std::vector<uint8_t>(8)});
        IndexedQueue queue;
        if (label) queue.steps.emplace_back(SyncStep{SyncStep::release,0,8,constants,1,UINT64_MAX});
        queue.steps.emplace_back(IndexedDrawStep{});
        bool rejected = false;
        try {
            execute_indexed_passes(input,queue,[&](auto&, auto, auto) -> IndexedPassResult {
                check(!label);
                return {input.resources,0,0};
            });
        } catch (const Error& error) {
            rejected = std::string_view(error.reason) == (label ? "missing_range" : "indexed_write_table_alias");
        }
        check(rejected);
    }
    ordered_passes(true, true, false);
    ordered_passes(false, true, false);
    ordered_passes(true, false, false);
    ordered_passes(true, true, true);
    auto c = fixture();
    const auto original = c;
    const std::array<float,4> value{1, 0.5f, 0, 0.25f};
    std::vector<uint8_t> storage(bytes, 0xad);
    std::vector<Snapshot> memory{
        {header, c.resources[0].bytes}, {code, c.resources[1].bytes},
        {target, storage}, {constants, {reinterpret_cast<const uint8_t*>(value.data()), sizeof(value)}}};
    auto evaluate = [&] {
        const auto queue = CommandReducer{}.reduce_indexed({c.commands.words, memory}, c.commands.address);
        return indexed_clear(c, std::get<GridStep>(queue.steps.at(0)), memory);
    };
    const auto result = evaluate();
    check(result.address == target && result.bytes.size() == bytes);
    constexpr std::array<uint8_t,4> bgra{0, 128, 255, 64};
    for (std::size_t i = 0; i < bytes; ++i) check(result.bytes[i] == bgra[i % 4]);
    auto reject = [&](std::string_view reason) {
        try { evaluate(); }
        catch (const Error& e) { check(reason == e.reason && e.offset == 30); return; }
        throw std::runtime_error("invalid indexed clear accepted");
    };
    auto change = [&](unsigned at, Word v, std::string_view reason) {
        const auto saved = std::exchange(c.commands.words.at(at), v);
        reject(reason);
        c.commands.words[at] = saved;
    };
    change(2, 1, "invalid_indexed_clear_origin");
    change(5, 16, "unsupported_indexed_clear_layout");
    change(10, 0, "invalid_indexed_program");
    change(15, 0, "unsupported_indexed_clear_layout");
    change(21, 0xd1b00f2e, "unsupported_linear_bgra_image");
    change(26, target, "indexed_clear_alias");
    change(28, 2, "buffer_bounds");
    change(31, 15, "invalid_indexed_clear_extent");
    change(34, 0x61, "invalid_indexed_clear_grid");
    memory[1].data = original.resources[1].bytes;
    c.resources[1].bytes[0] ^= 1;
    reject("changed_indexed_clear_program");
    memory[1].data = c.resources[1].bytes;
    reject("unsupported_indexed_clear_kernel");
    c.resources[1].bytes[0] ^= 1;
    memory.back().data = memory.back().data.first(12);
    reject("missing_range");
    memory.back().data = {reinterpret_cast<const uint8_t*>(value.data()), sizeof(value)};
    memory[2].data = std::span(storage).first(bytes-1);
    reject("missing_range");
    check(c.resources == original.resources && c.commands == original.commands &&
          storage == std::vector<uint8_t>(bytes, 0xad));
}
