#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC sampler mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view msg(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (msg.ends_with(where) || msg.contains(where + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unproven sampler reload");
}

int main() {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    // s40:43 first supplies the sampler for image s8:15, then gets
    // overwritten from a different range. Only the complement reloads
    // the original sampler into s44:47. Its sample uses explicit LOD 0.
    const Code code{
        0xf4080a00,0xfa000030,lgkm,
        0xbe98047e,0xbefe0a7e,0x7e080280,0x7e0a0280,
        0xf0800108,0x01420204,vm,
        0xf4080a00,0xfa000040,lgkm,
        0x7c0804f2,0xbeea246a,0xbf880001,0x7e040281,
        0x8afe7e6a,0xbf880006,0xf4080b00,0xfa000030,lgkm,
        0xf09c0108,0x01620204,vm,
        0xbefe046a,0xbefe0418,0xf800180f,0x02020202,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads[0].raw && stage.reads[0].offset == 48 &&
          stage.reads[0].bytes == 16 && stage.reads[1].offset == 64);
    check(stage.samples.size() == 1 && stage.samples[0] == Sample{{-1,8},{0,0}});
    check(stage.source.contains("texel88 = (!p52) ? image0.sample(state0,") &&
          stage.source.contains("join100_2 = !p52 ? as_type<uint>(texel88.x) : r64;"));

    // The original read need not be first. Its slot and index must
    // survive the later recycling of s40:43.
    auto shifted = code;
    shifted.insert(shifted.begin(),{0xf4080c00,0xfa000010,lgkm});
    const auto moved = lower(shifted);
    check(moved.samples.size() == 1 && moved.samples[0] == Sample{{-1,8},{1,0}} &&
          moved.reads.size() == 3 && moved.reads[1].slot != moved.reads[0].slot);

    Word users[2]{0x1000,0};
    uint8_t data[32]{};
    Snapshot memory[]{{0x1030,{data,16}},{0x1040,{data+16,16}}};
    const auto bound = archive_graphics::bind(stage.reads,users,memory);
    check(bound.size() == 2 && bound[0].data.data() == data && bound[0].data.size() == 16);
    memory[0].data = memory[0].data.first(15);
    try { archive_graphics::bind(stage.reads,users,memory); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }

    auto change = [&](unsigned n, Word word, unsigned pc = 76) {
        auto bad = code;
        bad[n] = word;
        reject(bad,pc);
    };
    change(1,0xfa000040);  // no earlier binding of the exact range
    change(19,0xf4080b01); // different pointer pair
    change(20,0xfa000034); // partial overlap
    change(20,0xfa000040); // already bound but never sampled
    change(23,0x01640204); // different image
    change(23,0x01420204); // wrong sampler destination
    change(12,lgkm|0x100); // pending work from before the split
    change(21,lgkm|0x100);
    change(24,vm|1);
    change(25,0xbefe0416,72);
    change(22,0xf0800108,88); // ownership does not establish derivatives

    for (unsigned reg : {0u,1u,8u,15u}) {
        auto stale = code;
        stale.insert(stale.begin()+13,0xbe800380u | (reg<<16));
        reject(stale,80); // original pointer or image changed after the sample
    }

    auto tail = code;
    ++tail[18];
    tail.insert(tail.begin()+25,0x10040502); // v2 *= v2 after VM drain
    check(lower(tail).source.contains("join104_2 = !p52 ? r100 : r64;"));
    tail[25] = 0x1004042c; // private sampler is not a scalar multiplier
    reject(tail,76);

    auto escape = code;
    escape.insert(escape.begin()+26,0x7e00022c);
    reject(escape,104);
}
