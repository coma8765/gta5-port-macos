#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("sample vote mismatch at " + std::to_string(at.line()));
}

static void rejects(std::string_view reason, auto operation) {
    try { operation(); }
    catch (const Error& error) {
        check(error.reason == reason);
        return;
    }
    throw std::runtime_error("accepted invalid binding");
}

int main() {
    // Every covered lane compares the same retired s40. Only the live
    // branch reads the image and sampler table. The second sample uses
    // direct user words so a shifted slot cannot pass the view check.
    const std::vector<Word> code{
        0xf4200a06,0xfa000004,0xbf8cc07f, // buffer(s12)[1] -> s40, drain LGKM
        0xbefc0312,0xbe98047e,0xbefe0a7e,
        0x7c0900f9,0x86860028,             // VCC = s40 > 0
        0x8a986a18,0xbf840013,0xbefe0a18,
        0xf40c1808,0xfa000000,0xf4081408,0xfa000020,0xbf8cc07f,
        0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,
        0xf0800108,0x02980206,0xf0800108,0x00400306,0xbf8c3f70,0xbefe0418,
        0xf800180f,0x03020302,0xbf810000,0xbefe0480,0xf8001c00,0,0xbf810000};
    PixelRequest request;
    auto& users = request.users;
    users.resize(18);
    users[12] = 0x2000;
    users[13] = 16u<<16;
    users[14] = 1;
    users[15] = 0x4dfac;
    std::array<Word,4> data{0,0x3f800000};
    std::array<Word,12> table{0x90,0x43800000,0x80004000,0x90000fac,63,0,0,0,0x92};
    std::array<uint8_t,512> direct{17}, indirect{41};
    Snapshot memory[]{
        {0x2000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}},
        {0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
        {0x8000,direct},{0x9000,indirect}};
    request.memory = std::span(memory).first(1);
    auto lower = [&](const auto& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto resolve = [&](const PixelStage& stage) {
        auto buffers = archive_graphics::bind(stage.reads,users,request.memory);
        std::vector<SampleView> views;
        for (const auto& sample : stage.samples)
            views.push_back(resolve_sample(sample,stage.reads,buffers,users,request.memory));
        return views;
    };
    const auto off = lower(code);
    check(off.specialized() && off.reads.size() == 1 && off.samples.empty() &&
          off.buffers.empty() && !off.source.contains(".sample(") &&
          !off.source.contains("[[texture(") && !off.source.contains("[[sampler(") &&
          off.source.contains("discard_fragment") && resolve(off).empty());
    users.resize(16); // even the pointer pair can be absent on the disabled path
    check(resolve(lower(code)).empty());
    users.resize(18);
    data[1] = 0;
    rejects("stale_scalar_predicate",[&]{ resolve(off); });
    const auto on = lower(code);
    check(on.specialized() && on.reads.size() == 3 && on.samples.size() == 2 &&
          on.samples[0] == Sample{{1,0},{2,0}} && on.samples[1] == Sample{{-1,0},{-1,8}});
    auto active = [&]{ return resolve(on); };
    rejects("invalid_scalar_pointer",active);
    data[1] = 0x3f800000;
    rejects("stale_scalar_predicate",active);
    data[1] = 0x80000000; // -0 keeps the live branch
    users[16] = 0x1000;
    std::copy(table.begin(),table.end(),users.begin());
    users[0] = 0x80;
    rejects("missing_range",active);
    request.memory = memory;
    const auto views = active();
    check(views.size() == 2 && views[0].image.bytes[0] == 41 && views[1].image.bytes[0] == 17);
    // A direct sample needs the same proof even without any table loads.
    auto direct_only = code;
    direct_only.erase(direct_only.begin()+20,direct_only.begin()+22);
    direct_only.erase(direct_only.begin()+11,direct_only.begin()+16);
    direct_only[9] -= 7;
    const auto one = lower(direct_only);
    check(one.reads.size() == 1 && one.samples.size() == 1 &&
          resolve(one).at(0).image.bytes[0] == 17);
    table[8] ^= 1;
    rejects("unsupported_sampler",active);
    table[8] ^= 1;
    table[3] = 0;
    rejects("unsupported_image",active);
    table[3] = users[3];
    memory[3].data = memory[3].data.first(511);
    rejects("missing_range",active);
    memory[3].data = indirect;
    auto rejected = [&](const auto& words, std::string_view reason) {
        try { lower(words); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what()).contains(reason));
            return;
        }
        throw std::runtime_error("accepted unproven vote or sample");
    };
    auto invalid = [&](unsigned index, Word replacement, std::string_view reason) {
        auto words = code;
        words[index] = replacement;
        rejected(words,reason);
    };
    // A subsequent per-lane comparison supersedes the scalar vote, even
    // with a complete table and a previously disabling scalar value.
    data[1] = 0x3f800000;
    auto mixed = code;
    mixed.insert(mixed.begin()+8,0x7d840480);
    rejected(mixed,"unproven pixel scalar read path at byte 48");
    direct_only.insert(direct_only.begin()+8,0x7d840480);
    rejected(direct_only,"at byte 64");
    // An unconditional predicate read is mandatory even on a skip.
    memory[0].data = memory[0].data.first(4);
    rejects("missing_range",[&]{ lower(code); });
    rejects("missing_range",[&]{ resolve(off); });
    memory[0].data = {reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)};
    data[1] = 0;
    invalid(2,0xbf8cc17f,"at byte 24");  // predicate pending
    invalid(10,0xbefe0418,"at byte 32"); // exact instead of WQM
    invalid(15,0xbf8cc17f,"at byte 80"); // table pending
    invalid(24,0xbf8c3f71,"at byte 104"); // sample pending
    invalid(7,0x86860029,"at byte 24");  // undefined scalar
    request.memory = {};
    rejects("missing_range",active);
    rejected(code,"unproven pixel scalar read path");
}
