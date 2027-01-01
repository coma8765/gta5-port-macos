#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f, vm = 0xbf8c3f70;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("guarded quad mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message(e.what());
        if ((!message.ends_with(where) && !message.contains(where+" ")) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe guarded quad");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

static void invalid(auto resolve, std::string_view why = "missing_range") {
    try { resolve(); }
    catch (const Error& e) { check(e.reason == why); return; }
    throw std::runtime_error("accepted incomplete guarded binding");
}

constexpr auto unknown = "unproven pixel scalar read path";

static void buffer_arm() {
    // The common reload proves the parent, but its single child does
    // not cover any of the three requests inside the guarded arm.
    const Code mixed{
        0x7e000280,0x7e020280,0x7e080280,0x7d840680,
        0xbea8246a,0xbf88000e,0x7e0002f2,
        0xf4080808,0xfa000020,drain,     // s32:35 from s16:17
        0xf4280c10,0xfa000010,           // s48:51
        0xf4280d10,0xfa000030,           // s52:55
        0xf4201a90,0xfa000004,drain,     // VCC_LO
        0x7e000230,0x7e020235,0x7e08026a,
        0xbefe0428,0xf4080908,0xfa000020,drain,
        0xf4200e12,0xfa000040,drain,
        0x7e0a0238,0xf800180f,0x05040100,0xbf810000};
    reject(mixed,28,unknown);
    // Remove the optional requests to isolate the three mixed-lane joins.
    auto local = mixed;
    local.erase(local.begin()+6,local.begin()+17);
    local[5] -= 11;
    local[6] = 0x7e000204;
    local[7] = 0x7e020205;
    local[8] = 0x7e080206;
    const auto merged = lower(local);
    check(merged.source.contains("join36_0 = p12 ? r24 : r0;") &&
          merged.source.contains("join36_1 = p12 ? r28 : r4;") &&
          merged.source.contains("join36_4 = p12 ? r32 : r8;"));
    auto full = mixed, empty = mixed;
    full[4] = 0xbea8247e;
    empty[4] = 0xbea82480;
    const auto live = lower(full), skip = lower(empty);
    check(live.reads.size() == 6 && skip.reads.size() == 2);
    check(live.reads[0].slot == live.reads[4].slot && live.reads[5].parent == 4);
    check(skip.reads[1].parent == 0 && skip.reads[1].offset == 64);
    check(skip.source.contains("uint4(r0, r4, r8, r108)"));
    check(live.source.contains("uint4(r68, r72, r76, r108)"));
    for (unsigned n = 1; n <= 3; ++n) {
        const auto& r = live.reads[n];
        check(r.parent == 0 && r.bytes == (n == 3 ? 4 : 16) &&
              r.offset == (n == 1 ? 16 : n == 2 ? 48 : 4));
        auto bad = full;
        bad[16] |= 0x100; // leave a scalar request outstanding
        bad[17] = full[16+n];
        reject(bad,68,"scalar dataflow");
    }
    auto bad = full;
    bad[9] |= 0x100;
    reject(bad,40,"scalar dataflow");
    bad = full;
    bad.insert(bad.begin()+10,0xbea10380); // stale s33 after drain
    ++bad[5];
    reject(bad,44,"scalar dataflow");
    bad = full;
    bad.insert(bad.begin()+4,0xbe910380); // replace high pointer word
    reject(bad,32);
    bad = empty;
    bad[20] = 0xbefe042a;
    reject(bad,20);

    std::array<Word,18> users{};
    users[16] = 0x1000;
    const std::array<Word,4> descriptor{0x2000,16u<<16,5,0x4dfac}, quad{1,2,3,4};
    const std::array<Word,1> word{7};
    Snapshot memory[]{{0x1020,bytes(descriptor)},{0x2040,bytes(word)},
                      {0x2010,bytes(quad)},{0x2030,bytes(quad)},{0x2004,bytes(word)}};
    check(archive_graphics::bind(skip.reads,users,std::span(memory).first(2)).size() == 2);
    auto resolve = [&]{ return archive_graphics::bind(live.reads,users,memory); };
    check(resolve().size() == 5);
    for (auto& range : memory) {
        auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        invalid(resolve);
        range.data = saved;
    }
}

static void sampler_arm() {
    // Two independent samples. The first consumes the guarded sampler
    // before its SGPRs are reused. The common load precedes the restore.
    const Code mixed{
        0x7e0802f0,0x7e0a02f0,0x7e000280,0x7e020280,0x7d840680,
        0xbeac246a,0xbf880013,0x7e0002f2,
        0xf4081408,0xfa000020,          // sampler s80:83
        0xf40c1808,0xfa000040,drain,    // image s96:103
        0xf09c0708,0x02980604,          // v6:8
        0xf09c0108,0x00400904,          // v9 from direct descriptors
        0xf4081408,0xfa000000,drain,    // overwrite s80:83
        vm+1,0x7e000306,vm,0x7e020309,0x7e080307,0x7e0a0308,
        0xf4080a08,0xfa000000,0xbefe042c,drain,
        0xf800180f,0x05040100,0xbf810000};
    reject(mixed,32,unknown);
    auto full = mixed, empty = mixed;
    full[5] = 0xbeac247e;
    empty[5] = 0xbeac2480;
    const auto live = lower(full), skip = lower(empty);
    check(skip.reads.size() == 1 && skip.reads[0].offset == 0 && skip.samples.empty());
    check(skip.source.contains("uint4(r8, r12, r0, r4)"));
    check(live.reads.size() == 4 && live.samples.size() == 2 &&
          live.samples[0] == Sample{{1,0},{0,0}} && live.samples[1] == Sample{{-1,0},{-1,8}});
    check(live.source.contains("uint4(r84, r92, r96, r100)"));
    auto bad = full;
    bad[12] |= 0x100;
    reject(bad,52);
    bad = full;
    bad[20] = vm+2; // neither result ready
    for (unsigned n = 0; n < 3; ++n) {
        bad[21] = 0x7e000306+n;
        reject(bad,84);
    }
    bad = full;
    bad[22] = vm+1; // second result still pending
    reject(bad,92);
    bad = full;
    bad.insert(bad.begin()+13,0xbed10380); // stale sampler word
    ++bad[6];
    reject(bad,56);
    bad = empty;
    ++bad[6]; // branch into the common load
    reject(bad,24);

    std::array<Word,18> users{0x80,0x43800000,0x80004000,0x90000fac,63,0,0,0,0x92};
    users[16] = 0x1000;
    std::array<Word,4> sampler{0x92}, common{};
    const std::array<Word,8> image{0x90,0x43800000,0x80004000,0x90000fac,63,0,0,0};
    std::array<uint8_t,512> first{11}, second{22};
    Snapshot memory[]{{0x1000,bytes(common)},{0x1020,bytes(sampler)},
                      {0x1040,bytes(image)},{0x9000,first},{0x8000,second}};
    check(archive_graphics::bind(skip.reads,users,std::span(memory).first(1)).size() == 1);
    auto resolve = [&] {
        const auto bound = archive_graphics::bind(live.reads,users,memory);
        for (unsigned n = 0; n < 2; ++n) {
            auto view = resolve_sample(live.samples[n],live.reads,bound,users,memory);
            check(view.image.bytes[0] == (n ? 22 : 11));
        }
    };
    resolve();
    sampler[0] ^= 1;
    invalid(resolve,"unsupported_sampler");
    sampler[0] ^= 1;
    for (auto& range : memory) {
        auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        invalid(resolve);
        range.data = saved;
    }
}

int main() {
    buffer_arm();
    sampler_arm();
}
