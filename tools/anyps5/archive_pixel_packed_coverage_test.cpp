#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("packed coverage mismatch at line " + std::to_string(at.line()));
}

static PixelRequest draw(unsigned width) {
    return draw_pixel_request([&](unsigned reg) -> std::optional<unsigned> {
        switch (reg) {
        case 0x2c08: case 0xa318: return 1;
        case 0x2c09: case 0xa390: case 0xa3b0: return 0;
        case 0x2c0a: return 0xf0u << 12;
        case 0xa1b3: case 0xa1b4: return 0x302; // position.x in v2
        case 0xa1b6: return width == 32 ? 0x8000 : 0;
        case 0xa1c5: return 4;
        case 0xa08f: case 0xa08e: return 15;
        case 0xa31c: return (12u << 2) | (7u << 8);
        default: return {};
        }
    },{});
}

static auto lower(const Code& code, const PixelRequest& request) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, const PixelRequest& request, std::string_view reason = {},
                   std::source_location at = std::source_location::current()) {
    try { lower(code,request); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(reason)) throw;
        return;
    }
    check(false,at);
}

// Compare the guest's whole-wave branches (native IEEE less-than) with
// the emitted per-fragment condition (ordered integer representations).
static void masks(Code code, unsigned width) {
    constexpr Word values[]{0x80000000,0x3f000000,0x3f800000,0x7fc01234,
                            0xff800000,0x7f800000,0xffc01234,0x00000001};
    const auto order = [](Word v) {
        if (!(v & 0x7fffffffu)) return 0x80000000u;
        return v >> 31 ? ~v : v ^ 0x80000000u;
    };
    const auto wave = ~0ull >> (64-width);
    bool bypass = false, mixed = false, helpers_only = false, empty_exit = false;
    for (Word limit : {0x3f000000u,0xbf000000u,0x7fc00001u}) {
        code[8] = limit;
        const auto source = lower(code,draw(width)).source;
        check(source.contains("rdna_compare(r8, " + std::to_string(limit) + "u, 1u)") &&
              source.contains("unordered ? 8u : a < b ? 1u") && source.contains("p48 = !(p36);"));
        for (auto covered : {0ull,1ull,2ull,3ull,0x5555555555555555ull,wave,wave ^ (wave >> 1)}) {
            covered &= wave;
            for (unsigned shift = 0; shift < std::size(values); ++shift) {
                uint64_t quad = 0, exec = 0, exports = 0;
                for (unsigned lane = 0; lane < width; ++lane) {
                    const auto bit = 1ull << lane;
                    if (!(covered & (15ull << (lane & ~3u)))) continue;
                    quad |= bit;
                    const Word x = values[(lane+shift) % std::size(values)];
                    if (std::bit_cast<float>(x) < std::bit_cast<float>(limit)) exec |= bit;

                    const bool ordered = (x & 0x7fffffffu) <= 0x7f800000u &&
                                         (limit & 0x7fffffffu) <= 0x7f800000u;
                    if (!(ordered && order(x) < order(limit))) exports |= covered & bit;
                }
                auto saved = covered;
                if (exec) saved &= ~exec;
                const bool disabled = exec && !saved;
                const auto packing = disabled ? 0 : quad;
                check((packing & saved) == exports);
                bypass |= !exec && covered;
                mixed |= saved && saved != covered;
                helpers_only |= exec && !(exec & covered);
                empty_exit |= disabled && (quad & ~exec);
            }
        }
    }
    check(bypass && mixed && helpers_only && empty_exit);
}

int main() {
    // Original coverage in s24:25, expanded quad in VCC. Both packs
    // overwrite one of their own inputs, after the local restore.
    const Code code{
        0xbe98047e,0xbefe0a7e,0x7e080302,0x7e0a0280,0x7e0c02f2,0x7e0e02f3,
        0xbeea047e,0xbe8b03ff,0x3f000000,0x7c2216f9,0x86060004,0xbf880002,
        0x8a987e18,0xbf840007,0xbefe046a,0x5e080b04,0x5e0e0f06,0xbefe0418,
        0xf8001c0f,0x704,0xbf810000,0xbefe0480,0xf8001c00,0,0xbf810000};
    reject(code,{},"missing pixel render state for packed export at byte 72");
    for (unsigned width : {32u,64u}) {
        masks(code,width);
        const auto stage = lower(code,draw(width));
        const auto& source = stage.source;
        check(stage.formats == 4 && stage.write_mask == 15 && stage.samples.empty() && stage.reads.empty());
        check(source.contains("r8 = as_type<uint>(position.x);") &&
              source.contains("p36 = rdna_compare(r8, 1056964608u, 1u);") &&
              source.contains("p48 = !(p36);") &&
              source.contains("r60 = pack_rtz(r8) | (pack_rtz(r12) << 16);") &&
              source.contains("r64 = pack_rtz(r16) | (pack_rtz(r20) << 16);"));
        const auto discard = source.find("if (!p48) discard_fragment();");
        check(source.find("r64 = ") < discard && discard < source.find("out.color0 = ") &&
              source.contains("as_type<half2>(r60)") && source.contains("as_type<half2>(r64)"));
    }

    const auto request = draw(64);
    auto bad = request;
    bad.verified_draw = false;
    reject(code,bad,"missing pixel render state");
    bad = request;
    bad.formats.reset();
    reject(code,bad,"missing pixel render state");
    bad.formats = 5;
    reject(code,bad,"packing/format mismatch");
    bad = request;
    bad.target_mask = 0;
    reject(code,bad,"disabled pixel export target");

    // A different pair can own the local save. Neither half of either
    // pair may double as the literal definition or be overwritten.
    auto local = code;
    local[6] = 0xbe94047e;
    local[14] = 0xbefe0414;
    check(lower(local,request).source == lower(code,request).source);
    for (Word reg : {20u,21u,24u,25u}) {
        auto alias = local;
        alias[7] = 0xbe8003ffu | (reg << 16);
        alias[9] = 0x7c2200f9u | (reg << 9);
        reject(alias,request);
        auto clobber = local;
        clobber.insert(clobber.begin()+7,0xbe800380u | (reg << 16));
        reject(clobber,request);
    }
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,Word>>{
        {1,0xbf800000}, {6,0xbe98047e}, // no WQM, aliased saves
        {8,0}, {8,0x00000001}, {9,0x7c2816f9}, {9,0x7c2214f9}, {10,0x8606001f}, // unproved compare
        {11,0xbf880001}, {11,0xbf880005}, {11,0xbf890002}, // wrong EXECZ
        {12,0x8a987e14}, {12,0x8a986a18}, {12,0x8a947e18}, // wrong input or result
        {13,0xbf850007}, {13,0xbf840006}, {13,0xbf840008}, // wrong SCC edge
        {14,0xbefe0418}, {14,0xbf800000}, {17,0xbefe046a}, {17,0xbf800000},
        {15,0x7e080304}, {15,0x5e080b1f}, // wrong pack or undefined VGPR
        {16,0x5e0e0f04}, {16,0x5e0e0906}, {16,0x5e080f06}, // clobbered source or destination
        {18,0xf8001c00}, {18,0xf800180f}, {18,0xf8001c03}, {19,0x407},
        {20,0xbf800000}, {21,0xbefe0481}, {22,0xf8001c01}, {22,0xf8001c10},
        {22,0xf8001800}, {22,0xf8000c00}, {23,1}, {24,0xbf800000}}) {
        auto changed = code;
        changed[index] = word;
        if (index == 24) changed.push_back(0xbf810000); // keep the malformed tail decodable
        reject(changed,request);
    }
    auto changed = code;
    std::swap(changed[15],changed[17]);
    reject(changed,request);
    changed = code;
    std::swap(changed[1],changed[2]); // v4 was never defined on helpers
    reject(changed,request);
    changed = code;
    changed.insert(changed.begin()+6,{0xbf820001,0xbf800000}); // non-linear prefix
    reject(changed,request);

    // A waited prefix can issue memory unconditionally. Moving that
    // issue onto the SCC1 path would speculate even on an empty wave.
    for (bool scalar : {false,true}) {
        const Code load = scalar ? Code{0xf4200a00,0xfa000000,0xbf8cc07f} :
                                   Code{0xf0800108,0x00400804,0xbf8c3f70};
        auto prefix = code;
        prefix.insert(prefix.begin()+6,load.begin(),load.end());
        const auto stage = lower(prefix,request);
        check((scalar ? stage.reads.size() : stage.samples.size()) == 1);
        prefix[8] |= scalar ? 0x100 : 1;
        reject(prefix,request);
        reject(prefix,{},scalar ? "at byte 60 " : "at byte 48 "); // before the raw format check
        auto conditional = code;
        conditional[13] += load.size();
        conditional.insert(conditional.begin()+15,load.begin(),load.end());
        reject(conditional,request);
    }
}
