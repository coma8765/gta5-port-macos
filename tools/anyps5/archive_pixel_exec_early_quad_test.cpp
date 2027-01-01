#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f, vm = 0xbf8c3f70;
constexpr auto unknown = "unproven pixel scalar read path";

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("early EXEC quad mismatch at line " + std::to_string(site.line()));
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
    throw std::runtime_error("accepted unsafe early EXEC read");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

static void invalid(auto resolve, std::string_view why = "missing_range") {
    try { resolve(); }
    catch (const Error& e) { check(e.reason == why); return; }
    throw std::runtime_error("accepted incomplete guarded binding");
}

static void pending_quad() {
    // A VM wait leaves the mandatory scalar quad pending. The first
    // LGKM drain is inside the arm, so the bypass needs its own drain.
    const Code mixed{
        0xf4080808,0xfa000010,drain,     // s32:35 via s16:17
        0x7e000280,0x7e020280,0x7e0802f2,
        0xf4280e10,0xfa0000c0,vm,       // s56:59, [192,208)
        0x7d840680,0xbeb4246a,0xbf880012,
        0xf4080c08,0xfa000010,drain,    // same table entry into s48:51
        0xf42c0018,0xfa000020,drain,    // s0:7
        0x7e000207,
        0xf4281018,0xfa000050,          // s64:67
        0xf4300818,0xfa000080,drain,    // s32:47
        0x7e020243,0x7e08022f,
        0xf4281118,0xfa0000d0,drain,    // s68:71, adjacent to mandatory quad
        0x7e080247,
        0xbefe0434,drain,0x7e0a0238,
        0xf800180f,0x05040100,0xbf810000};
    reject(mixed,48,unknown);
    auto isolated = mixed;
    isolated[8] = drain;
    reject(isolated,60,unknown); // parent alone cannot cover the first child
    auto full = mixed, empty = mixed;
    full[10] = 0xbeb4247e;
    empty[10] = 0xbeb42480;
    const auto live = lower(full), skip = lower(empty);
    check(live.reads.size() == 7 && skip.reads.size() == 2);
    check(live.reads[0].slot == live.reads[2].slot && live.reads[1].parent == 0);
    check(skip.source.contains("uint4(r12, r16, r20, r128)"));
    check(live.source.contains("uint4(r72, r96, r116, r128)"));
    constexpr unsigned offsets[]{32,80,128,208}, sizes[]{32,16,64,16};
    for (unsigned n = 0; n < 4; ++n) {
        const auto& read = live.reads[n+3];
        check(read.parent == 2 && read.offset == offsets[n] && read.bytes == sizes[n] &&
              read.slot != live.reads[1].slot);
    }

    auto bad = empty;
    bad[31] = vm;
    reject(bad,128,"scalar dataflow");
    bad[10] = full[10];
    check(lower(bad).reads.size() == 7); // taken arm already drained s56
    for (auto [wait,consumer] : {std::pair{14,60},{17,72},{23,96},{28,116}}) {
        bad = full;
        bad[wait] |= 0x100;
        reject(bad,consumer,"scalar dataflow");
    }
    bad = full;
    bad.insert(bad.begin()+15,0xbeb10380); // stale descriptor after drain
    ++bad[11];
    reject(bad,64,"scalar dataflow");
    bad = empty;
    bad[30] = 0xbefe0436;
    reject(bad,44);

    std::array<Word,18> users{};
    users[16] = 0x1000;
    std::array<Word,4> descriptor{0x2000,16u<<16,14,0x4dfac};
    std::array<uint8_t,64> data{};
    const auto quad = std::span(data).first(16);
    Snapshot memory[]{{0x1010,bytes(descriptor)},{0x20c0,quad},{0x2020,std::span(data).first(32)},
                      {0x2050,quad},{0x2080,data},{0x20d0,quad}};
    auto bypass = [&]{ return archive_graphics::bind(skip.reads,users,std::span(memory).first(2)); };
    auto resolve = [&]{ return archive_graphics::bind(live.reads,users,memory); };
    check(bypass().size() == 2 && resolve().size() == 6);
    for (auto& range : memory) {
        auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        invalid(resolve);
        range.data = saved;
    }
    --descriptor[2];
    invalid(resolve,"buffer_bounds");
    check(bypass().size() == 2);
}

static void replaced_sample() {
    // The same physical registers hold different table entries. The
    // first sample drives the mask and must remain available on bypass.
    const Code mixed{
        0x7e0802f0,0x7e0a02f0,0x7e000280,0x7e020280,0x7e100280,
        0xf4081408,0xfa000020,0xf40c1808,0xfa000000,drain,
        0xf09c0108,0x02980604,vm,0x7c040c80,
        0xbeb0246a,0xbf88000c,0x7e0002f2,
        0xf4081408,0xfa000030,0xf40c1808,0xfa000040,drain,
        0xf09c0108,0x02980704,vm,
        0x7e000307,0x7e020307,0x7e100307,
        0xbefe0430,0xf800180f,0x06080100,0xbf810000};
    reject(mixed,68,unknown);
    auto same_sampler = mixed;
    same_sampler[18] = same_sampler[6];
    reject(same_sampler,68,unknown); // no isolated drain
    same_sampler.insert(same_sampler.begin()+19,drain);
    ++same_sampler[15];
    reject(same_sampler,80,unknown); // still missing the image

    auto full = mixed, empty = mixed;
    full[14] = 0xbeb0247e;
    empty[14] = 0xbeb02480;
    const auto live = lower(full), skip = lower(empty);
    check(skip.reads.size() == 2 && skip.samples.size() == 1 &&
          skip.samples[0] == Sample{{1,0},{0,0}});
    check(live.reads.size() == 4 && live.samples.size() == 2 &&
          live.samples[0] == skip.samples[0] && live.samples[1] == Sample{{3,0},{2,0}});
    check(skip.source.contains("uint4(r8, r12, r16, as_type<uint>(texel40.x))"));
    check(live.source.contains("uint4(r100, r104, r108, as_type<uint>(texel40.x))"));

    auto bad = full;
    bad[12] = vm+1;
    reject(bad,52);
    bad = full;
    bad[21] = drain+0x100;
    reject(bad,88);
    bad = full;
    bad[24] = vm+1;
    reject(bad,100);
    bad = full;
    bad.insert(bad.begin()+22,0xbed10380);
    ++bad[15];
    reject(bad,92); // stale sampler
    bad = full;
    bad.insert(bad.begin()+14,0xbe910380);
    reject(bad,72); // pointer high word overwritten
    bad = empty;
    ++bad[15];
    reject(bad,60);

    // Isolate mixed-lane selection from the missing wave-wide proof.
    auto local = mixed;
    local.erase(local.begin()+16,local.begin()+25);
    local[15] -= 9;
    local[16] = 0x7e0002f2;
    local[17] = 0x7e0202f2;
    local[18] = 0x7e1002f2;
    const auto joined = lower(local);
    check(joined.source.contains("join76_0 = p52 ? r64 : r8;") &&
          joined.source.contains("join76_1 = p52 ? r68 : r12;") &&
          joined.source.contains("join76_8 = p52 ? r72 : r16;"));

    std::array<Word,18> users{};
    users[16] = 0x1000;
    const std::array<Word,8> original{0x80,0x43800000,0x80004000,0x90000fac,63,0,0,0};
    auto replacement = original;
    replacement[0] = 0x90;
    const std::array<Word,4> sampler{0x92};
    auto other = sampler;
    std::array<uint8_t,512> first{11}, second{22};
    Snapshot memory[]{{0x1000,bytes(original)},{0x1020,bytes(sampler)},{0x8000,first},
                      {0x1030,bytes(other)},{0x1040,bytes(replacement)},{0x9000,second}};
    auto resolve = [&](const PixelStage& stage, std::span<const Snapshot> data) {
        const auto bound = archive_graphics::bind(stage.reads,users,data);
        for (unsigned n = 0; n < stage.samples.size(); ++n) {
            const auto view = resolve_sample(stage.samples[n],stage.reads,bound,users,data);
            check(view.image.bytes[0] == (n ? 22 : 11));
        }
    };
    auto active = [&]{ resolve(live,memory); };
    auto bypass = [&]{ resolve(skip,std::span(memory).first(3)); };
    active();
    bypass();
    for (auto& range : std::span(memory).subspan(3)) {
        auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        invalid(active);
        bypass();
        range.data = saved;
    }
    other[0] ^= 1;
    invalid(active,"unsupported_sampler");
    bypass();
}

int main() {
    pending_quad();
    replaced_sample();
}
