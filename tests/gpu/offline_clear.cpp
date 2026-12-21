#include "offline_clear.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Address entry = 0x2202000000, tile = 0x3202000000, input = 0x4202000000;
using Pixel = std::vector<uint8_t>;

SubmissionCapture fixture() {
    SubmissionCapture c{Origin::generated, 2, 1, 0x5000};
    c.commands = {0x10000, {
        0xc0037600, 0x207, 8, 8, 1,
        0xc0027600, 0x20c, Word(entry >> 8), Word(entry >> 40),
        0xc0027600, 0x212, 0x402c0081, 0xb98,
        0xc00c7600, 0x240, Word(tile >> 8), 56u << 20, 0, 0xd1b00fac, 0, 0x700000, 0, 0,
        Word(input), (16u << 16) | Word(input >> 32), 1, 0x4dfac,
        0xc0031500, 1, 1, 1, 0x41}};
    Resource header{0x20000, std::vector<uint8_t>(320)};
    auto put = [&](size_t offset, auto value) {
        std::memcpy(header.bytes.data() + offset, &value, sizeof(value));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, entry);
    put(32, header.address + 152);
    put(64, 320u);
    put(68, 160u);
    header.bytes[92] = 2;
    put(152, std::array<Word, 4>{0x20c, Word(entry >> 8), 0x20d, Word(entry >> 40)});
    // Generated GFX1030 program. Load s20:s23 before computing coordinates
    // in v0:v2, then route Z,Y,W,X into v3:v6 in reverse issue order.
    constexpr auto mov = [](Word v, Word s) { return 0x7e000200u | (v << 17) | s; };
    constexpr Word words[]{
        0xf4280504, 0xfa000000, 0xd7460000, 0x0401060c, 0xd7460001, 0x0405060d,
        mov(2,14), 0xbf8cc07f, mov(6,20), mov(5,23), mov(4,21), mov(3,22),
        0xf0200f28, 0x00000300, 0xbf810000
    };
    Resource code{entry, std::vector<uint8_t>(160, 0xcc)};
    std::memcpy(code.bytes.data(), words, sizeof(words));
    constexpr float rgba[]{1.f, 0.25f, -1.f, 0.5f};
    Resource constant{input, std::vector<uint8_t>(16)};
    std::memcpy(constant.bytes.data(), rgba, sizeof(rgba));
    c.resources = {header, code, constant, {tile, std::vector<uint8_t>(65536, 0x5a)}};
    return c;
}

CommandEvent dispatch(const SubmissionCapture& c) {
    return CommandReducer{}.reduce({c.commands.words, {}}).at(0);
}

void reject(std::string_view reason, auto change) {
    auto c = fixture();
    change(c);
    for (bool inspect : {true, false}) {
        try {
            if (inspect) inspect_clear(c, dispatch(c));
            else offline_clear(c, dispatch(c));
        } catch (const Error& e) {
            if (reason == e.reason) continue;
            throw;
        }
        throw std::runtime_error("malformed clear accepted");
    }
}

void verify(const SubmissionCapture& c, Pixel expected) {
    inspect_clear(c, dispatch(c));
    auto result = offline_clear(c, dispatch(c));
    if (result.address != tile || result.bytes.size() != 65536 ||
        !std::ranges::equal(std::span(result.bytes).first(expected.size()), expected) ||
        !std::ranges::all_of(std::span(result.bytes).subspan(expected.size()), [](auto b) { return b == 0x5a; }))
        throw std::runtime_error("incorrect clear or damaged tile padding");
}
}

int main(int argc, char** argv) try {
    reject("missing_range", [](auto& c) { c.resources.pop_back(); });
    reject("missing_range", [](auto& c) { c.resources[2].bytes.pop_back(); });
    reject("missing_clear_header", [](auto& c) { c.resources[0].bytes[90] = 1; });
    reject("invalid_clear_grid", [](auto& c) { c.commands.words.back() = 0x61; });
    reject("unsupported_clear_layout", [](auto& c) { c.commands.words[2] = 4; });
    reject("unsupported_clear_image", [](auto& c) { c.commands.words[17] = 1; });
    reject("invalid_clear_swizzle", [](auto& c) { c.commands.words[18] ^= 1; });
    reject("unsupported_clear_image", [](auto& c) { c.commands.words[16] = 57u << 20; });
    reject("invalid_clear_swizzle", [](auto& c) { c.commands.words[16] = 20u << 20; });
    reject("invalid_clear_position", [](auto& c) { c.resources[1].bytes[12] ^= 1; });
    reject("invalid_clear_move", [](auto& c) { c.resources[1].bytes[32] ^= 8; });
    reject("invalid_clear_store", [](auto& c) { c.resources[1].bytes[52] ^= 1; });
    reject("missing_clear_end", [](auto& c) { c.resources[1].bytes[56] ^= 1; });
    reject("nonfinite_clear_color", [](auto& c) { c.resources[2].bytes[3] = 0x7f; });
    auto c = fixture();
    if (argc == 2 && std::string_view(argv[1]) == "--inspect") {
        const auto before = c;
        inspect_clear(c, dispatch(c));
        return c == before ? 0 : 1;
    }
    verify(c, {0,64,128,255});
    c.commands.words[18] = 0xd1b00f2e;
    verify(c, {128,64,0,255});

    auto constants = [&](std::array<Word, 4> raw) {
        std::memcpy(c.resources[2].bytes.data(), raw.data(), sizeof(raw));
    };
    // Identity descriptor, shader swizzle Z,Y,W,X. Narrow unsigned writes
    // saturate rather than discarding the upper bits.
    c.commands.words[16] = 60u << 20;
    c.commands.words[18] = 0xd1b00fac;
    constants({256, 127, 11, 0xffffffff});
    verify(c, {11,127,255,255});

    c.commands.words[16] = 20u << 20;
    c.commands.words[18] = 0xd1b00204;
    constants({0, 1, 0x12345678, 2});
    verify(c, {0x78,0x56,0x34,0x12});

    c.commands.words[16] = 71u << 20;
    c.commands.words[18] = 0xd1b00fac;
    // Just below 2, smallest half subnormal, negative zero, finite overflow.
    // The first component distinguishes truncation from nearest rounding.
    constants({0x47800000, 0x33800000, 0x3fffffff, 0x80000000});
    verify(c, {0xff,0x3f, 1,0, 0,0x80, 0xff,0x7b});
    // NaN with low payload only, infinity, negative overflow and underflow.
    constants({0x33000000, 0x7f800000, 0x7f800001, 0xff7fffff});
    verify(c, {1,0x7c, 0,0x7c, 0xff,0xfb, 0,0});
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return std::string_view(e.reason) == "metal_unavailable" ? 77 : 1;
}
