#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;
constexpr uint32_t drain = 0xbf8cc07f;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pixel entry mismatch at line " + std::to_string(at.line()));
}

static PixelRequest layout(unsigned address, unsigned enabled) {
    PixelRequest r;
    r.linked = true;
    r.formats = 9;
    r.input_address = address;
    r.input_enable = enabled;
    return r;
}

static auto lower(const Code& code, const PixelRequest& request) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

int main() {
    // EXECZ skips both loads. The last word of the first batch
    // feeds the multiply, and an unconditional word covers both batches.
    const Code arm{
        0x7e000200,0x7e020281,0x7d820080,0xbe98246a,0xbf880008,
        0xf42c0802,0xfa000020,drain,0x10000827,
        0xf4280a02,0xfa000000,drain,0x7e02022b,
        0xbefe0418,0xf4200b02,0xfa00003c,drain,
        0xf800180f,0x01000100,0xbf810000};
    // Both edges reach a fresh x8 load after restore. Its last word
    // aliases the guarded address but must never use the guarded value.
    const Code restored{
        0xf4200a00,0xfa000000,drain,0x7e000204,0x7e020280,
        0x7d840080,0xbea2246a,0xbf880004,
        0xf4201a80,0xfa00001c,drain,0x7e00026a,0xbefe0422,
        0xf42c0900,0xfa000000,drain,0x1002082b,
        0xf800180f,0x01000100,0xbf810000};
    auto reject = [](const Code& code, const PixelRequest& request, std::string expected) {
        try { lower(code,request); }
        catch (const std::runtime_error& e) {
            const std::string_view message(e.what());
            if (message == expected || message.starts_with(expected+" (")) return;
            throw;
        }
        throw std::runtime_error("accepted invalid input, expected " + expected);
    };

    // A disabled pair before center still occupies two slots. Moving
    // center back to v0 and reserving X and Y instead puts Z at v4.
    const auto x = layout(0x103,0x102);
    const auto z = layout(0x702,0x402);
    for (const auto* code : {&arm,&restored}) {
        const auto pc = code == &arm ? 32 : 64;
        const auto missing = "undefined v4 at byte " + std::to_string(pc);
        reject(*code,{},"pixel input layout unavailable for " + missing);
        reject(*code,layout(0,0),missing);
        reject(*code,layout(0x702,0x002),missing);
        reject(*code,layout(0x602,0x402),missing); // dropped disabled X shifts Z to v3
        reject(*code,layout(0x302,0x402),"unsupported_pixel_inputs");
        const auto scalar = code == &arm ? "p20_7" : "b0[7]";
        const auto product = "as_type<float>(" + std::string(scalar) +
                             ") * as_type<float>(as_type<uint>(position.";
        check(lower(*code,x).source.contains(product+"x"));
        check(lower(*code,z).source.contains(product+"z"));

        auto overwritten = *code;
        overwritten.insert(overwritten.begin(),0x7e080281); // v4 = 1 before EXEC
        const auto written = lower(overwritten,z);
        check(!written.source.contains("position.z") && written.source.contains(" * as_type<float>(r0)"));
    }

    auto next = arm;
    next[8] += 1u << 9; // same operation, v5
    check(lower(next,layout(0x303,0x202)).source.contains("position.y"));
    reject(next,z,"undefined v5 at byte 32");
    reject(next,layout(0x303,0x102),"undefined v5 at byte 32");
    reject(next,{},"pixel input layout unavailable for undefined v5 at byte 32");

    const auto guarded = lower(arm,z);
    check(guarded.source.contains("p20_7 = (p8) ? eight56[15] : 0u;") &&
          guarded.source.contains("join52_0 = p8 ? r32 : r0;") &&
          guarded.source.contains("join52_1 = p8 ? r48 : r4;"));
    const auto joined = lower(restored,z);
    check(joined.source.contains("p32 = p20 ? b0[7] : 0u;") &&
          joined.source.contains("join48_0 = p20 ? r44 : r12;") &&
          joined.source.contains("uint4(join48_0, r64, join48_0, r64)"));

    // Both paths must bind the full mandatory prefix, even on the skip.
    auto coverage = [](const auto& stage, unsigned root, unsigned bytes) {
        std::array<uint32_t,8> users{};
        users[root] = 0x1000;
        users[root+1] = 16u << 16;
        users[root+2] = bytes/16;
        users[root+3] = 0x4dfac;
        std::array<uint8_t,64> data{};
        ps5::gpu::Snapshot memory[]{{0x1000,std::span(data).first(bytes)}};
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        check(bound.size() == 1 && bound.front().data.size() == bytes);
        memory[0].data = std::span(data).first(bytes-1);
        try { archive_graphics::bind(stage.reads,users,memory); }
        catch (const ps5::gpu::Error& e) {
            check(std::string_view(e.reason) == "missing_range");
            return;
        }
        throw std::runtime_error("accepted short pixel prefix");
    };
    coverage(guarded,4,64);
    coverage(joined,0,32);

    for (unsigned index : {7,11}) {
        auto bad = arm;
        bad[index] |= 0x100;
        reject(bad,z,"unproven pixel scalar read path at byte 20");
    }
    auto bad = arm;
    bad[15] -= 4; // mandatory prefix ends a word short
    reject(bad,z,"unproven pixel scalar read path at byte 20");
    bad = restored;
    bad[10] |= 0x100;
    reject(bad,z,"unproven pixel scalar read path at byte 32");
    bad = restored;
    bad[15] |= 0x100; // post-restore scalar dependency
    reject(bad,z,"unsupported pixel scalar dataflow at byte 64");
}
