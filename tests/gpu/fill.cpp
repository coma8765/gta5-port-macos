#include "gpu/fill_dispatch.hpp"
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr std::array<Word, 9> fixture{ // tests/gpu/fill.s
    0xd7460001, 0x04010c08, 0x7e0c0206, 0x7e080204, 0x7e0e0207,
    0x7e0a0205, 0xe01c2000, 0x80000401, 0xbf810000
};
constexpr Address pc = 0x123456780100, target = 0x4321fffffff0;
constexpr std::array<Word, 4> value{0x7fc00023, 0x80000000, 3, UINT32_MAX};

void check(bool ok) {
    if (!ok) throw std::runtime_error("fill mismatch");
}

void rejects(auto run, std::string_view reason, std::size_t where) {
    try {
        run();
    } catch (const Error& e) {
        if (e.reason != reason || e.offset != where) throw;
        return;
    }
    throw std::runtime_error("invalid fill accepted");
}

void translate() {
    auto shader = fixture;
    const auto program = decode_fill(shader);
    shader.fill(0);
    check(program.channels() == std::array<Word, 4>{0, 1, 2, 3});
    const auto source = emit_fill(program);
    check(source.find("fill_main") != std::string::npos);
    check(source.find("dst[x] = value.xyzw;") != std::string::npos);
    // Relocate the data block to v0..3, overwriting v0 only after computing
    // the index. Route s7 and s4 to opposite ends of the stored uint4.
    shader = fixture;
    shader[0] = 0xd7460006;
    shader[2] = 0x7e040206;
    shader[3] = 0x7e060204;
    shader[4] = 0x7e000207;
    shader[5] = 0x7e020205;
    shader[7] = 0x80000006;
    const auto swapped = decode_fill(shader);
    check(swapped.channels() == std::array<Word, 4>{3, 1, 2, 0});
    check(emit_fill(swapped).find("value.wyzx") != std::string::npos);

    for (std::size_t n = 0; n < fixture.size(); ++n) {
        const auto at = n == 1 || n == 7 ? n - 1 : n;
        rejects([&]{ decode_fill(std::span(fixture).first(n)); }, "truncated_shader", at);
    }
    auto bad = [](std::size_t n, Word word, std::string_view reason) {
        auto code = fixture;
        code[n] = word;
        const auto at = n == 1 || n == 7 ? n - 1 : n;
        try {
            decode_fill(code);
        } catch (const Error& e) {
            if (reason != e.reason || at != e.offset) throw;
            check(e.stage && std::string_view(e.stage) == "compute" && e.operation == code[at]);
            return;
        }
        throw std::runtime_error("malformed fill instruction accepted");
    };
    bad(0, 0xd7460101, "invalid_fill_index"); // modifier
    bad(0, 0xd7460008, "invalid_fill_index"); // beyond v7
    for (Word bit = 1; bit; bit <<= 1) bad(1, fixture[1] ^ bit, "invalid_fill_index");
    bad(2, 0x7e020206, "invalid_fill_move"); // overwrites the index
    bad(2, 0x7e0c0208, "invalid_fill_move"); // reads group id as data
    bad(2, 0x7e0c0306, "invalid_fill_move"); // VGPR source
    bad(2, 0x7e100206, "invalid_fill_move"); // beyond v7
    bad(3, 0x7e0c0204, "invalid_fill_move"); // redefines v6
    for (Word bit = 1; bit; bit <<= 1) bad(6, fixture[6] ^ bit, "invalid_fill_store");
    for (Word binding : {0x80010401u, 0x81000401u, 0x80000400u, 0x80000301u, 0x8000ff01u})
        bad(7, binding, "invalid_fill_binding");
    bad(8, 0xbf800000, "missing_fill_end");
    std::vector<Word> extra(fixture.begin(), fixture.end());
    extra.push_back(0xbf810000);
    rejects([&]{ decode_fill(extra); }, "fill_trailing_code", 9);
}

std::vector<Word> dispatch(Word threads) {
    return {0xc0037600, 0x207, 64, 1, 1,
            0xc0027600, 0x20c, Word(pc >> 8), Word(pc >> 40),
            0xc0027600, 0x212, 0x402c0041, 0x90,
            0xc0087600, 0x240, Word(target), Word(target >> 32) | 0x100000, threads, 0x4bfac,
            value[0], value[1], value[2], value[3],
            0xc0031500, threads, 1, 1, 0x61};
}

FillDispatch bind_fill(std::span<const Word> words) {
    return FillDispatch(CommandReducer{}.reduce({words, {}}).at(0));
}

void binding() {
    for (Word n : {64u, 128u, 24576u, max_fill_threads}) {
        const auto fill = bind_fill(dispatch(n));
        const auto dst = fill.destination();
        check(fill.threads() == n && fill.payload() == value && fill.entry() == pc);
        check(dst.address == target && dst.records == n && dst.stride == 16 && dst.size == 16*n);
    }
    auto words = dispatch(64);
    auto bad = [&](std::size_t index, Word value, std::string_view reason) {
        auto copy = words;
        copy[index] = value;
        rejects([&]{ bind_fill(copy); }, reason, 23);
    };
    for (auto index : {2, 3, 4, 11, 12}) bad(index, words[index] ^ 1, "unsupported_compute_layout");
    bad(27, 0x41, "invalid_fill_grid");
    for (Word n : {1u, 63u, 65u, max_fill_threads + 64, 0xffffffc0u})
        rejects([&]{ bind_fill(dispatch(n)); }, "invalid_fill_grid", 23);
    bad(8, 0x100, "invalid_compute_entry");
    bad(15, 2, "invalid_fill_destination");
    for (auto i : {16, 17, 18}) bad(i, words[i] ^ 0x10000, "invalid_fill_destination");
    bad(17, 63, "invalid_fill_destination");
    bad(17, 65, "invalid_fill_destination");
    auto past_end = words;
    past_end[16] = 0x10ffff;
    rejects([&]{ bind_fill(past_end); }, "buffer_overflow", 0);
    auto zero = words;
    zero[7] = zero[8] = 0;
    rejects([&]{ bind_fill(zero); }, "invalid_compute_entry", 23);
    zero = words;
    zero[15] = 0;
    zero[16] = 0x100000;
    rejects([&]{ bind_fill(zero); }, "invalid_fill_destination", 23);
    for (Word start : {0x204, 0x205, 0x206}) {
        auto shifted = words;
        shifted.insert(shifted.begin(), {0xc0017600, start, 1});
        rejects([&]{ bind_fill(shifted); }, "invalid_fill_grid", 26);
    }
    auto no_alpha = words;
    no_alpha[13] = 0xc0077600;
    no_alpha.erase(no_alpha.begin() + 22);
    rejects([&]{ bind_fill(no_alpha); }, "missing_register", 22);
    auto alias = words;
    alias[15] = Word(pc - 16);
    alias[16] = 0x100000 | Word(pc >> 32);
    rejects([&]{ bind_fill(alias); }, "compute_alias", 23);

    const auto fill = bind_fill(words);
    std::vector<uint8_t> bytes(320, 0xcd);
    for (unsigned i = 0; i < fixture.size(); ++i)
        for (unsigned j = 0; j < 4; ++j)
            bytes[256 + 4*i + j] = uint8_t(fixture[i] >> (8*j));
    Snapshot resource[]{{pc - 256, bytes}};
    check(fill.code(resource) == fixture);
    resource[0].data = std::span(bytes).first(256 + 35);
    rejects([&]{ fill.code(resource); }, "missing_range", 0);
    resource[0].data = bytes;
    bytes[256 + 28] ^= 1;
    rejects([&]{ fill.code(resource); }, "invalid_fill_binding", 6);
}

void generic_footprint() {
    const auto words = dispatch(max_fill_threads + fill_group_size);
    const auto event = CommandReducer{}.reduce({words, {}}).at(0);
    rejects([&]{ FillDispatch bounded(event); }, "invalid_fill_grid", 23);
    const auto footprint = decode_fill_footprint(event);
    check(footprint.program == pc);
    check(footprint.output.address == target);
    check(footprint.output.records == max_fill_threads + fill_group_size);
    check(footprint.output.stride == 16);
    check(footprint.output.size == std::size_t(footprint.output.records) * 16);
    check(footprint.data == value);

    constexpr Word padded_4k_records = 30u * 17u * 65536u / 16u;
    const auto frame_fill = dispatch(padded_4k_records);
    const auto frame_event = CommandReducer{}.reduce({frame_fill, {}}).at(0);
    rejects([&]{ (void)FillDispatch(frame_event); }, "invalid_fill_grid", 23);
    check(FillDispatch(frame_event, FillBudget::ordered_frame).destination().size == 33423360u);
    const auto oversized = dispatch((32u * 1024u * 1024u) / 16u + fill_group_size);
    const auto oversized_event = CommandReducer{}.reduce({oversized, {}}).at(0);
    rejects([&]{ (void)FillDispatch(oversized_event, FillBudget::ordered_frame); }, "invalid_fill_grid", 23);

    const auto largest = dispatch(0xffffffc0u);
    const auto largest_event = CommandReducer{}.reduce({largest, {}}).at(0);
    const auto largest_footprint = decode_fill_footprint(largest_event);
    check(largest_footprint.output.size == std::size_t(0xffffffc0u) * 16);
}
}

int main() try {
    translate();
    binding();
    generic_footprint();
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
