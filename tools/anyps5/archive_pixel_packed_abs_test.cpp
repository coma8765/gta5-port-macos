#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("packed ABS mismatch at line " + std::to_string(at.line()));
}

// Compile the integer Metal kernel as C++ and check its text against the
// emitted function. A change to the shader cannot silently stale this test.
namespace cpu {
using uint = Word;
#define KERNEL(...) constexpr auto source = #__VA_ARGS__; __VA_ARGS__
KERNEL(
inline uint pack_rtz(uint bits) {
    uint sign = (bits >> 16) & 0x8000u;
    uint e = (bits >> 23) & 255u;
    uint m = bits & 0x7fffffu;
    if (e == 255u) return sign | 0x7c00u | (m ? 0x200u | (m >> 13) : 0u);
    if (e > 142u) return sign | 0x7bffu;
    if (e >= 113u) return sign | ((e-112u) << 10) | (m >> 13);
    if (e < 103u) return sign;
    return sign | ((m | 0x800000u) >> (126u-e));
}
)
#undef KERNEL
}

static std::string compact(std::string s) {
    std::erase_if(s,[](char c) { return c == ' ' || c == '\n' || c == '\t'; });
    return s;
}

static void conversion() {
    // Independent inverse map: enumerate every positive finite binary16
    // value exactly, then find the greatest magnitude <= the input.
    std::vector<float> values;
    for (int h = 0; h < 0x7c00; ++h) {
        const int exponent = h / 1024, fraction = h % 1024;
        values.push_back(std::ldexp(float(fraction + (exponent ? 1024 : 0)),
                                    exponent ? exponent-25 : -24));
    }
    auto reference = [&](Word bits) -> Word {
        const Word sign = bits >> 31 ? 0x8000 : 0;
        const Word magnitude = bits & 0x7fffffff;
        if (magnitude > 0x7f800000) return sign | 0x7e00 | ((magnitude / 8192) % 512);
        if (magnitude == 0x7f800000) return sign | 0x7c00;
        auto end = std::upper_bound(values.begin(),values.end(),std::bit_cast<float>(magnitude));
        return sign | Word(end-values.begin()-1);
    };
    auto pair = [&](Word low, Word high) {
        const Word packed = cpu::pack_rtz(low) | (cpu::pack_rtz(high & 0x7fffffffu) << 16);
        check((packed & 0xffffu) == reference(low));
        check((packed >> 16) == (reference(high) & 0x7fffu));
    };
    for (float x : values) {
        const auto bits = std::bit_cast<Word>(x);
        for (Word sign : {0u,0x80000000u}) {
            pair(bits | sign,(bits+1) | sign);
            pair((bits+1) | sign,bits | sign);
            if (bits) pair((bits-1) | sign,(bits-1) | sign);
        }
    }
    for (Word bits : {0u,1u,0x007fffffu,0x00800000u,0x47800000u,0x7f7fffffu,
                      0x7f800000u,0x7f800001u,0x7fc12345u,0x7fffffffu}) {
        pair(bits,bits | 0x80000000u);
        pair(bits | 0x80000000u,bits);
    }
}

static auto lower(const Code& code, PixelRequest request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, PixelRequest request = {}) {
    try { lower(code,request); }
    catch (const std::invalid_argument& e) {
        // OP_SEL is rejected by the pinned decoder before pixel lowering.
        if (code[10] != 0xd52f0a01u ||
            std::string_view(e.what()) != "VOP3 source modifiers are not implemented") throw;
        return;
    }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains("at byte 40")) throw;
        return;
    }
    throw std::runtime_error("accepted unsupported packed ABS");
}

int main() {
    conversion();
    // The branch replaces only v4. v5 retains the negative zero through
    // the restore. The second pack overwrites v1 after the first consumes it.
    const Code code{
        0x7e0802f3,0x7e0a02ff,0x80000000,0x7e0202f2,0x7c020480,
        0xbe92246a,0xbf880001,0x7e0802f2,0xbefe0412,0x5e000301,
        0xd52f0201,0x20b04,0xf8001c0f,0x100,0xbf810000};
    const auto stage = lower(code);
    check(compact(stage.source).contains(compact(cpu::source)));
    check(stage.source.contains("join32_4 = p16 ? r28 : r0;") &&
          stage.source.contains("r40 = pack_rtz(join32_4) | (pack_rtz((r4 & 0x7fffffffu)) << 16);") &&
          stage.source.contains("as_type<half2>(r40)"));
    for (bool live : {false,true}) {
        auto arm = code;
        arm[5] = live ? 0xbe92247e : 0xbe922480;
        check(lower(arm).source.contains(live ? "r40 = pack_rtz(r28)" : "r40 = pack_rtz(r0)"));
    }
    // Destination aliases the high operand. Both reads must still use
    // the pre-instruction definitions.
    auto alias = code;
    alias[11] = 0x20304;
    check(lower(alias).source.contains("r40 = pack_rtz(join32_4) | (pack_rtz((r12 & 0x7fffffffu)) << 16);"));

    PixelRequest request;
    request.linked = true;
    auto linked = code;
    linked[4] = 0x7c020280; // use defined v1 without position routing
    reject(linked,request);
    request.linked = false;
    request.float_mode = 0x80;
    check(lower(code,request).source == stage.source);
    request.float_mode = 0;
    reject(code,request);
    for (Word mask : {0x100u,0x300u,0x400u,0x800u,0x8000u}) {
        auto bad = code;
        bad[10] ^= mask; // extra ABS, low ABS only, unused ABS, OP_SEL, clamp
        reject(bad);
    }
    for (Word mask : {1u<<18,1u<<27,1u<<29,1u<<30,1u<<31,1u<<8,1u<<17}) {
        auto bad = code;
        bad[11] ^= mask; // SRC2, OMOD, NEG or scalar selector
        reject(bad);
    }
}
