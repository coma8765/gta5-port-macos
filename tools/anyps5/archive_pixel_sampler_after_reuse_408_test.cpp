#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "archive_sample_view.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("sampler reuse mismatch at line " + std::to_string(at.line()));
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
    throw std::runtime_error("accepted unproven implicit sample");
}

int main() {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    // A(UV) owns the sampler. B(2*UV) supplies the split and uses the
    // same coordinates as the later A(2*UV). Both components are live
    // in WQM before EXEC narrows. Neither sample proves a complete quad
    // in the complement of the per-lane B.r > 0 comparison.
    const Code code{
        0xf4080a00,0xfa000030,lgkm,0xbefc0320,0xbe98047e,0xbefe0a7e,
        0xc8080000,0xc80c0100,0xc8090001,0xc80d0101,
        0xf0800108,0x01420802,
        0x06080502,0x060a0703,
        0xf0800308,0x00e40604,vm,
        0x7c020c80,0xbeea246a,0xbf880001,0x7e0e0308,
        0x8afe7e6a,0xbf880006,0xf4080b00,0xfa000030,lgkm,
        0xf0800108,0x01620704,vm,
        0xbefe046a,0xbefe0418,0xf800180f,0x07070707,0xbf810000};
    reject(code,104);
    auto same = code;
    same[27] = 0x01620702; // even identical UV cannot prove helper participation
    reject(same,104);

    auto explicit_lz = code;
    explicit_lz[26] = 0xf09c0108;
    const auto mixed = lower(explicit_lz);
    check(mixed.reads.size() == 1 && mixed.samples.size() == 2 &&
          mixed.samples[0] == Sample{{-1,8},{0,0}} && mixed.samples[1] == Sample{{-1,16},{-1,28}});
    check(mixed.source.contains("texel40 = image0.sample(state0, float2(as_type<float>(as_type<uint>(in.attr0.x))") &&
          mixed.source.contains("texel56 = image1.sample(state1, float2(as_type<float>(r48), as_type<float>(r52)))") &&
          mixed.source.contains("p68 = rdna_compare(0u, as_type<uint>(texel56.x), 1u)") &&
          mixed.source.contains("texel104 = (!p68) ? image0.sample(state0, float2(as_type<float>(r48), as_type<float>(r52)), level(0.0f))") &&
          mixed.source.contains("join116_7 = !p68 ? as_type<uint>(texel104.x) : r80;"));

    // A supported nearest, single-level B can select any subset of the
    // quad. UV components 1/8 and 3/8 double to the four texel centers.
    std::array<Word,32> users{};
    users[0] = 0x1000;
    users[28] = 0x92;
    for (unsigned base : {8u,16u}) {
        users[base] = base == 8 ? 0x80 : 0x90;
        users[base+1] = 0x43800000;
        users[base+2] = 0x80004000;
        users[base+3] = 0x90000fac;
        users[base+4] = 63;
    }
    std::array<Word,4> sampler{0x92};
    std::array<uint8_t,512> a{}, b{};
    Snapshot memory[]{{0x1030,{reinterpret_cast<const uint8_t*>(sampler.data()),16}},
                      {0x8000,a},{0x9000,b}};
    const auto bound = archive_graphics::bind(mixed.reads,users,memory);
    check(resolve_sample(mixed.samples[0],mixed.reads,bound,users,memory).image.bytes.data() == a.data());
    for (unsigned mask = 0; mask < 16; ++mask) {
        for (unsigned n = 0; n < 4; ++n)
            b[256*(n/2)+4*(n%2)] = (mask & (1u<<n)) ? 0 : 255;
        const auto view = resolve_sample(mixed.samples[1],mixed.reads,bound,users,memory).image;
        check(view.width == 2 && view.height == 2 && view.row_bytes == 256);
        unsigned complement = 0;
        for (unsigned n = 0; n < 4; ++n)
            if (!view.bytes[view.row_bytes*(n/2)+4*(n%2)]) complement |= 1u<<n;
        check(complement == mask);
    }

    auto full = code;
    full[18] = 0xbeea2480; // first arm empty, complement retains WQM
    const auto active = lower(full);
    check(active.source.contains("texel104 = (true) ? image2.sample(state2, float2(as_type<float>(r48), as_type<float>(r52)))") &&
          active.source.contains("uint4(as_type<uint>(texel104.x)"));
    auto skip = code;
    skip[18] = 0xbeea247e; // first arm covers EXEC, no reload, issue or drain in second
    const auto empty = lower(skip);
    check(empty.reads.size() == 1 && empty.samples.size() == 2 &&
          !empty.source.contains("texel104") && empty.source.contains("uint4(r80, r80, r80, r80)"));

    auto pending = code;
    pending[16] = vm|1; // B.r is still pending at the compare
    reject(pending,68);
    full[28] = vm|1; // the full complement cannot export an outstanding result
    reject(full,120); // queue checked after the EXEC restore
    explicit_lz[27] = 0x01620709; // missing coordinate definition
    reject(explicit_lz,104);
}
