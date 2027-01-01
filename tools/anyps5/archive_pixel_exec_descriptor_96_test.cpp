#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC descriptor control at " + std::to_string(at.line()));
}

static void reject(const Code& code, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (message.ends_with(reason) || message.contains(std::string(reason)+" ")) return;
        throw;
    }
    throw std::runtime_error("accepted unresolved EXEC descriptor");
}

// Even when both arms sample with the same entry, only the first needs
// the buffer at [32,48) and its two disjoint child spans.
static void conditional_children() {
    constexpr Word wait = 0xbf8cc07f, vm = 0xbf8c3f70;
    Code code{
        0xbefc031e,0xbe9e047e,0xbefe0a7e,
        0xc8100000,0xc8140100,0xc8110001,0xc8150101,
        0x7c020880,0xbe98246a,0xbf880012,0x7e060280,
        0xf408000e,0xfa000010,          // s0:3 sampler
        0xf408010e,0xfa000020,wait,     // s4:7 buffer
        0xf4240802,0xfa000830,wait,     // s32:33
        0x7e040220,0x7e060221,
        0xf4200902,0xfa000970,wait,     // s36
        0x7e040224,0xf09c0108,0x40004,vm,
        0x8afe7e18,0xbf880005,
        0xf408000e,0xfa000010,wait,0xf09c0108,0x40004,
        0xbefe0418,vm,0xbefe041e,0xf800180f,0,0xbf810000};
    reject(code,"unproven pixel scalar read path at byte 44");
    // Without the buffer, the first sampler still needs its own owner.
    auto distinct = code;
    distinct.erase(distinct.begin()+14,distinct.begin()+25);
    distinct[13] = wait;
    distinct[9] -= 11;
    distinct[12] = 0xfa000070;
    distinct[20] = 0xfa000080;
    reject(distinct,"unproven pixel scalar read path at byte 44");

    // Known arms drain locally before the restore.
    ++code[29];
    code.insert(code.begin()+35,vm);
    code[8] = 0xbe982480;
    const auto skip = lower(code);
    code[8] = 0xbe98247e;
    const auto live = lower(code);
    check(skip.reads.size() == 1 && skip.reads[0].offset == 16 && live.reads.size() == 4);
    check(skip.samples.size() == 1 && live.samples.size() == 1 &&
          skip.samples[0] == Sample{{-1,16},{0,0}} && live.samples[0] == skip.samples[0]);
    check(live.reads[0].offset == 16 && live.reads[1].offset == 32 &&
          live.reads[2].parent == 1 && live.reads[2].offset == 2096 && live.reads[2].bytes == 8 &&
          live.reads[3].parent == 1 && live.reads[3].offset == 2416 && live.reads[3].bytes == 4);
    for (auto [index,why] : {std::pair{18,"scalar dataflow at byte 76"},
                             std::pair{23,"scalar dataflow at byte 96"}}) {
        code[index] |= 0x100;
        reject(code,why);
        code[index] = wait;
    }

    std::array<Word,30> users{};
    users[28] = 0x1000;
    const std::array<Word,4> descriptor{0x2000,16u<<16,152,0x4dfac};
    std::array<uint8_t,16> sampler{};
    std::array<uint8_t,8> pair{};
    std::array<uint8_t,4> word{};
    Snapshot memory[]{{0x1010,sampler},{0x1020,{reinterpret_cast<const uint8_t*>(descriptor.data()),16}},
                      {0x2830,pair},{0x2970,word}};
    check(archive_graphics::bind(skip.reads,users,std::span(memory).first(1)).size() == 1);
    check(archive_graphics::bind(live.reads,users,memory).size() == 4);
    for (unsigned n : {2u,3u}) {
        auto full = memory[n].data;
        memory[n].data = full.first(full.size()-1);
        try { archive_graphics::bind(live.reads,users,memory); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range");
            memory[n].data = full;
            continue;
        }
        throw std::runtime_error("accepted a short child");
    }
}

int main() {
    conditional_children();
    // Save original EXEC in s30 and expand to WQM. VCC is both the
    // comparison and the destination of the inner EXEC save.
    constexpr Word wait = 0xbf8cc07f, vm = 0xbf8c3f70;
    const Code varying{
        0xbefc030e,0xbe9e047e,0xbefe0a7e,
        0xf4080806,0xfa000020,wait,
        0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,
        0x7e080280,0x7c020c80,0xbeea246a,0xbf880006,
        0xf4080806,0xfa000010,wait,
        0xf09c0108,0x01000406,vm,
        0xbefe046a,0xbefe041e,0xf800180f,0x04040404,0xbf810000};
    auto on = varying, off = varying;
    on[12] = 0xbeea247e;
    off[12] = 0xbeea2480;
    const auto active = lower(on);
    const auto skipped = lower(off);
    check(active.reads.size() == 2 && active.samples.size() == 1);
    check(skipped.reads.size() == 1 && skipped.samples.empty());
    check(active.reads[0].raw && active.reads[0].offset == 32 && active.reads[0].bytes == 16);
    check(active.reads[1].raw && active.reads[1].offset == 16 && active.reads[1].bytes == 16);
    check(active.samples[0] == Sample{{-1,0},{1,0}});
    check(skipped.reads[0].offset == 32 && !skipped.source.contains(".sample("));

    std::array<Word,14> users{0x80,0x43800000,0x80004000,0x90000fac,63};
    users[12] = 0x1000;
    std::array<Word,4> sampler{0x92};
    const std::array<uint8_t,512> image{27};
    auto bytes = [](const auto& data) {
        return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
    };
    const Snapshot memory[]{{0x1020,bytes(sampler)},{0x1010,bytes(sampler)},{0x8000,image}};
    auto resolve = [&](const PixelStage& stage, unsigned count) {
        const auto snapshots = std::span(memory).first(count);
        const auto buffers = archive_graphics::bind(stage.reads,users,snapshots);
        for (const auto& sample : stage.samples)
            check(resolve_sample(sample,stage.reads,buffers,users,snapshots).image.bytes[0] == 27);
    };
    resolve(skipped,1);
    resolve(active,3);
    auto missing = [&](unsigned count) {
        try { resolve(active,count); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        check(false);
    };
    missing(1); // adjacent sampler cannot cover the skipped entry
    missing(2); // descriptors alone cannot authorize the sampled image
    users[12] += 0x100;
    missing(3);
    users[12] -= 0x100;

    constexpr auto unknown = "unproven pixel scalar read path at byte 56";
    reject(varying,unknown);
    auto bad = on;
    bad[16] = 0xbf8cc17f;
    reject(bad,"sampler descriptor at byte 68"); // LGKM still pending
    bad = on;
    bad[19] = 0xbf8c3f71;
    reject(bad,"unsupported pixel operation at byte 84"); // VM still pending
    bad = varying;
    bad[20] = 0xbefe041e;
    reject(bad,"unsupported pixel operation at byte 52");

    // A raw reload alone can reuse the exact immutable entry, including
    // in a mixed wave. Moving the pointer or either endpoint loses proof.
    auto exact = varying;
    exact[15] = exact[4];
    exact[17] = 0x7e080220;
    exact.erase(exact.begin()+18,exact.begin()+20);
    exact[13] -= 2;
    const auto reused = lower(exact);
    check(reused.reads.size() == 2 && reused.reads[0].slot == reused.reads[1].slot);
    resolve(reused,1);
    bad = exact;
    bad[15] -= 4;
    reject(bad,unknown);
    bad = exact;
    bad[15] += 4;
    reject(bad,unknown);
    bad = exact;
    bad[14] = 0xf4080805;
    reject(bad,unknown);
    bad = exact;
    bad.insert(bad.begin()+12,0xbe8d0380);
    reject(bad,"unproven pixel scalar read path at byte 60");
    bad = exact;
    bad[16] = 0xbf8cc17f;
    reject(bad,unknown);

    // The same table span does not make an indirect child mandatory.
    auto child = exact;
    child.insert(child.begin()+17,{0xf4280910,0xfa000010,wait});
    child[13] += 3;
    child[20] = 0x7e080224;
    reject(child,"unproven pixel scalar read path at byte 68");
    child[12] = off[12];
    check(lower(child).reads.size() == 1);
    child[12] = on[12];
    const auto live = lower(child);
    check(live.reads.size() == 3 && live.reads[2].parent == 1 &&
          live.reads[2].offset == 16 && live.reads[2].bytes == 16);
    child[19] = 0xbf8cc17f;
    reject(child,"scalar dataflow at byte 80");
}
