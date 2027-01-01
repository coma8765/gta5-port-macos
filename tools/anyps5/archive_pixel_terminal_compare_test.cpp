#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("terminal comparison mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, const PixelRequest& request = {}, std::string_view why = {},
                   std::source_location at = std::source_location::current()) {
    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
    try { pixel_msl(program,request); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(why)) throw;
        return;
    }
    check(false,at);
}

static PixelRequest draw(unsigned width) {
    return draw_pixel_request([&](unsigned reg) -> std::optional<unsigned> {
        switch (reg) {
        case 0x2c08: case 0xa318: return 1;
        case 0x2c09: case 0xa390: case 0xa3b0: return 0;
        case 0xa1b3: case 0xa1b4: return 0x302;
        case 0xa1b6: return width == 32 ? 0x8000 : 0;
        case 0xa1c5: return 9;
        case 0xa08f: case 0xa08e: return 15;
        case 0xa31c: return (14u << 2) | (7u << 8);
        default: return {};
        }
    },{});
}

// Execute both scalar decisions on entire masks using native float LT.
// Compare with the emitted integer ordering and per-fragment discard.
static void masks(Code code, unsigned width) {
    const auto wave = ~0ull >> (64-width);
    auto order = [](uint32_t bits) {
        if (!(bits & 0x7fffffffu)) return 0x80000000u;
        return bits >> 31 ? ~bits : bits ^ 0x80000000u;
    };
    bool bypass = false, disabled = false, mixed = false, helpers_only = false;
    for (uint32_t limit : {0x3f000000u,0xbf000000u,0x7fc00001u,0xff800000u,0x7f800000u}) {
        code[7] = limit;
        const auto source = lower(code,draw(width)).source;
        check(source.contains("unordered ? 8u : a < b ? 1u") &&
              source.contains("bool p32 = !(rdna_compare(r8, " + std::to_string(limit) + "u, 1u));"));
        auto run = [&](uint64_t coverage, auto value) {
            uint64_t exec = 0, exports = 0;
            for (unsigned lane = 0; lane < width; ++lane) {
                const auto bit = 1ull << lane;
                const auto x = value(lane);
                if ((coverage & (15ull << (lane & ~3u))) &&
                    std::bit_cast<float>(x) < std::bit_cast<float>(limit)) exec |= bit;
                const bool nan = (x & 0x7fffffffu) > 0x7f800000u ||
                                 (limit & 0x7fffffffu) > 0x7f800000u;
                if (nan || order(x) >= order(limit)) exports |= coverage & bit;
            }
            auto vcc = coverage;
            if (!exec) bypass |= coverage != 0;
            else {
                helpers_only |= !(exec & coverage);
                vcc &= ~exec;
                if (!vcc) { // SCC0 clears EXEC and sends the disabled export
                    disabled = true;
                    check(!exports);
                    return;
                }
                mixed |= vcc != coverage;
            }
            check(vcc == exports); // both live edges restore VCC
        };
        // Every combination of entry and comparison bits in the last
        // quad. Repeat with another quad keeping the wave alive.
        for (uint64_t c = 0; c < 16; ++c) for (uint64_t lt = 0; lt < 16; ++lt) {
            const auto x = [&](unsigned lane) {
                return lane >= width-4 && (lt & (1u << (lane%4))) ? 0xbf800000u : 0x3f800000u;
            };
            run(c << (width-4),x);
            run((c << (width-4)) | 1,x);
        }
        constexpr uint32_t values[]{0,0x80000000,1,0x80000001,0x3f000000,0xbf000000,
                                    0x7fc00001,0xff800001,0xff800000,0x7f800000};
        for (auto c : {0ull,wave,wave & 0x5555555555555555ull}) {
            for (auto x : values) run(c,[&](unsigned){ return x; });
            run(c,[&](unsigned lane){ return values[lane % std::size(values)]; });
        }
    }
    check(bypass && disabled && mixed && helpers_only);
}

int main() {
    // Save coverage in VCC, expand EXEC, then compare position.x with
    // a literal in s19. The live export also reads the comparison VGPR.
    const Code code{
        0xbeea047e,0xbefe0a7e,0x7e100302,0x7e1202f2,0x7e140280,0x7e1602f3,
        0xbe9303ff,0x3f000000,0x7c2226f9,0x86060008,0xbf880002,0x8aea7e6a,
        0xbf840004,0xbefe046a,0xf800180f,0x0b0a0908,0xbf810000,
        0xbefe0480,0xf8001800,0,0xbf810000};
    const auto raw = lower(code);
    check(raw.formats == 9 && raw.write_mask == 15 && raw.samples.empty() && raw.reads.empty());
    check(raw.source.contains("r8 = as_type<uint>(position.x);") &&
          raw.source.contains("if (!p32) discard_fragment();\n"
                              "    out.color0 = as_type<float4>(uint4(r8, r12, r16, r20));") &&
          !raw.source.contains("simd_"));
    for (unsigned width : {32u,64u}) {
        masks(code,width);
        auto request = draw(width);
        for (unsigned mode : {0u,16u,32u,48u}) {
            request.float_mode = mode;
            check(lower(code,request).source == raw.source);
        }
        request.target_mask = 5;
        check(lower(code,request).write_mask == 5);
        request.target_mask = 0;
        reject(code,request,"disabled pixel export target");
        request = draw(width);
        request.color_info[0].reset();
        reject(code,request,"missing pixel destination format");
        request = draw(width);
        request.formats = 4;
        reject(code,request,"unsupported pixel uncompressed format");
        request.formats.reset();
        reject(code,request,"missing pixel render state");
    }

    for (auto [index,word] : std::initializer_list<std::pair<unsigned,uint32_t>>{
        {0,0xbe94047e}, {1,0xbf800000}, // different save, no expansion
        {6,0xbe9203ff}, {7,0}, {7,0x80000000}, {7,1}, // stale or flush-dependent threshold
        {8,0x7c2826f9}, {8,0x7c2224f9}, {9,0x8606001f}, // wrong condition, SGPR or VGPR
        {9,0x86160008}, {9,0xa6060008}, {9,0x86050008}, {9,0x86068008}, // NEG, ABS, subword, SD
        {10,0xbf880001}, {10,0xbf880003}, {10,0xbf890002}, // EXECZ edge
        {11,0x8aea7e14}, {11,0x8a947e6a}, {11,0x8aea146a}, {11,0xbf800000}, // stale VCC or SCC
        {12,0xbf840003}, {12,0xbf840005}, {12,0xbf850004}, // SCC0 edge
        {13,0xbefe0414}, {13,0xbf800000}, {14,0xf8001c0f}, {14,0xf8001803}, {14,0xf800080f},
        {14,0xf800181f}, {16,0xbf800000}, {17,0xbefe0481},
        {18,0xf8001801}, {18,0xf8001810}, {18,0xf8001c00}, {18,0xf8001000}, {19,1}, {20,0xbf800000}}) {
        auto bad = code;
        bad[index] = word;
        if (index == 20) bad.push_back(0xbf810000);
        reject(bad,{},"at byte 32"); // prove the whole suffix before consuming the comparison
    }
    auto bad = code;
    bad[15] = 0x0b0a091f;
    reject(bad,{},"undefined v31 at byte 56"); // ordinary live export read
    bad = code;
    std::swap(bad[1],bad[2]); // position copy never reached helpers
    reject(bad,{},"at byte 32");
    bad = code;
    bad.insert(bad.begin()+8,0xbe930381); // stale literal
    reject(bad,{},"at byte 36");
    bad = code;
    bad.insert(bad.begin()+6,0x7c020480); // replace coverage with a VCC predicate
    reject(bad,{},"at byte 24");
    for (unsigned reg : {106u,107u}) {
        bad = code;
        bad[6] = 0xbe8003ffu | (reg << 16);
        bad[8] = 0x7c2200f9u | (reg << 9);
        reject(bad);
        bad = code;
        bad.insert(bad.begin()+6,0xbe800380u | (reg << 16));
        reject(bad);
    }
    bad = code;
    bad.insert(bad.begin()+6,{0xbf820001,0xbf800000}); // non-linear prefix
    reject(bad);
    // The literal may replace a retired load into s19, never a pending one.
    auto alias = code;
    alias.insert(alias.begin()+6,{0xf42004c0,0xfa000000,0xbf8cc07f});
    check(lower(alias).reads.size() == 1);
    alias[8] |= 0x100;
    reject(alias,{},"scalar dataflow at byte 36");
    for (bool scalar : {false,true}) {
        // Waited loads may feed the prefix. A scalar or vector access
        // conditional on either wave decision cannot be speculated.
        const Code load = scalar ? Code{0xf4200a00,0xfa000000,0xbf8cc07f} :
                                   Code{0xf0800108,0x00400808,0xbf8c3f70};
        auto waited = code;
        waited.insert(waited.begin()+6,load.begin(),load.end());
        const auto stage = lower(waited);
        check((scalar ? stage.reads.size() : stage.samples.size()) == 1);
        waited[8] |= scalar ? 0x100 : 1;
        reject(waited,{},"at byte 44 ");
        for (unsigned pos : {11u,13u}) {
            bad = code;
            bad[pos == 11 ? 10 : 12] += load.size();
            bad.insert(bad.begin()+pos,load.begin(),load.end());
            reject(bad);
        }
    }
}
