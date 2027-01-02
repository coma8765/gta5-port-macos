#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("terminal depth mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, const PixelRequest& request = {}, std::string_view reason = {},
                   std::source_location at = std::source_location::current()) {
    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
    try { pixel_msl(program,request); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(reason)) throw;
        return;
    }
    check(false,at);
}

// Compare a full-wave execution of the two exits with the emitted lane
// test. The scalar input is 0.5f, so positive ordered bits above 0.5f
// through +infinity are precisely the lanes discarded by rdna_compare.
static void masks(unsigned width) {
    const auto wave = ~0ull >> (64-width);
    const auto high = 1ull << (width-1);
    constexpr uint32_t values[]{0x3e800000,0x3f000000,0x3f400000,0x80000000,
                                0x7f800000,0x7fc00001,0xff800000,0xffc00001};
    bool full = false, empty = false, partial = false, high_only = false;
    auto run = [&](uint64_t entry, auto x) {
        uint64_t vcc = 0, writes = 0;
        for (unsigned lane = 0; lane < width; ++lane) {
            const auto bit = 1ull << lane;
            const auto bits = x(lane);
            if (0.5f < std::bit_cast<float>(bits)) vcc |= entry & bit;
            if (!(bits > 0x3f000000u && bits <= 0x7f800000u)) writes |= entry & bit;
        }
        vcc = entry & ~vcc;
        if (!vcc) { // SCC0 clears EXEC and sends a disabled MRTZ.
            empty |= entry != 0;
            check(!writes);
            return;
        }
        const auto restored = vcc;
        full |= restored == wave;
        partial |= restored != entry;
        high_only |= restored == high;
        check(writes == restored);
    };
    for (auto entry : {0ull,high,wave,wave & 0x5555555555555555ull}) {
        for (auto bits : values) run(entry,[&](unsigned){ return bits; });
        run(entry,[&](unsigned lane){ return values[lane % std::size(values)]; });
        run(entry,[&](unsigned lane){ return lane == width-1 ? 0u : 0x3f800000u; });
    }
    check(full && empty && partial && high_only);
}

int main() {
    // Compare the old scalar VCC_HI with position.x before replacing
    // both VCC words. Position.y supplies a distinct, defined depth.
    constexpr uint32_t end = 0xbf810000, nop = 0xbf800000;
    const Code code{0xbeeb03ff,0x3f000000,0x7e100303,0x7c02046b,0x8aea6a7e,
                    0xbf840004,0xbefe046a,0xf8001881,8,end,0xbefe0480,0xf8001880,0,end};
    const auto stage = lower(code);
    check(!stage.formats && !stage.write_mask && stage.reads.empty() && stage.samples.empty());
    const auto& source = stage.source;
    check(source.contains("float depth [[depth(any)]];") && !source.contains("[[color(") &&
          !source.contains("simd_") && source.contains("unordered ? 8u : a < b ? 1u") &&
          source.contains("uint r8 = as_type<uint>(position.y);\n"
                          "    bool p12 = rdna_compare(1056964608u, as_type<uint>(position.x), 1u);\n"
                          "    bool p16 = !(p12);\n"
                          "    if (!p16) discard_fragment();\n"
                          "    out.depth = as_type<float>(r8);\n"
                          "    return out;"));
    for (unsigned width : {32u,64u}) masks(width);

    auto load = code;
    load.erase(load.begin(),load.begin()+2);
    load.insert(load.begin(),{0xf4201ac0,0xfa000000,0xbf8cc07f});
    const auto waited = lower(load);
    check(waited.reads.size() == 1 && waited.reads[0].bytes == 4 &&
          waited.source.contains("p16 = rdna_compare(b0[0], as_type<uint>(position.x), 1u);"));
    load[2] |= 0x100;
    reject(load,{},"scalar dataflow at byte 16");
    auto pending = code;
    pending.insert(pending.begin(),{0xf42004c0,0xfa000000}); // unrelated s19 is still in flight
    reject(pending,{},"at byte 24");

    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {0,0xbe9303ff}, {3,0x7c02046a}, {3,nop}, // undefined scalar or stale VCC
        {4,0x8aea7e6a}, {4,0x8a946a7e}, {4,nop}, // swapped masks, other pair, stale SCC
        {5,0xbf850004}, {5,0xbf840003}, {5,0xbf840005},
        {6,0xbefe0414}, {6,0xbefe0480}, {6,0xbefe0a6a}, {6,nop},
        {7,0xf8001801}, {7,0xf8001891}, {7,0xf8001081}, {7,0xf8000881}, {7,0xf8001c81},
        {8,0x108}, {9,nop}, {9,0xbf810001}, {10,0xbefe0481}, {10,0xbefe046a},
        {11,0xf8001800}, {11,0xf8001890}, {11,0xf8001080}, {11,0xf8000880},
        {11,0xf8001c80}, {12,8}, {13,nop}}) {
        auto bad = code;
        bad[index] = word;
        if (index == 13) bad.push_back(end);
        reject(bad);
    }
    for (unsigned mask = 0; mask < 16; ++mask) for (unsigned index : {7u,11u}) {
        auto bad = code;
        bad[index] = 0xf8001880u | mask;
        if (bad != code) reject(bad,{},"at byte 20");
    }
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {3,0xbf820001}, // bypass the compare
        {4,0xbeea0380}, {4,0xbeeb0380}, // overwrite either half of VCC
        {5,0x87148080}}) { // another SCC writer before the branch
        auto bad = code;
        bad.insert(bad.begin()+index,word);
        reject(bad);
    }
    auto jump = code;
    jump.insert(jump.begin()+3,{0xbf820001,nop});
    reject(jump,{},"at byte 28"); // require a straight-line prefix
    for (unsigned index : {6u,7u,9u,10u,11u,13u}) {
        auto bad = code;
        if (index < 10) bad[5] += 2;
        bad.insert(bad.begin()+index,{0xe0102000,0x80020404});
        reject(bad); // neither edge may hide a store
    }

    auto missing = code;
    missing[8] = 4;
    reject(missing,{},"pixel input layout unavailable for undefined v4 at byte 28");
    // Supplying position.z cannot establish depth routing or clamp state.
    PixelRequest linked;
    linked.linked = true;
    linked.input_enable = linked.input_address = 0x702;
    reject(missing,linked,"missing pixel render state for depth export");
    linked.verified_draw = true;
    linked.formats = 9;
    linked.shader_mask = linked.target_mask = 15;
    linked.color_info[0] = (14u << 2) | (7u << 8);
    reject(code,linked,"missing pixel render state for depth export");
    PixelRequest partial;
    partial.target_mask = 0;
    reject(code,partial,"missing pixel render state for depth export");
    partial = {};
    partial.formats = 0;
    reject(code,partial,"missing pixel render state for depth export");
    reject({0x7e100303,0xf8001881,8,end},{},"invalid pixel depth export target or mask");
}
