#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("filtered binding mismatch at " + std::to_string(at.line()));
}

// Mirror the CPU portion of replay. No activity flag or lane-local decision
// can remove an already declared scalar read or sample at this point.
static auto resolve(const PixelStage& stage, std::span<const Word> users,
                    std::span<const Snapshot> memory) {
    const auto buffers = archive_graphics::bind(stage.reads,users,memory);
    std::vector<SampleView> views;
    for (const auto& sample : stage.samples)
        views.push_back(resolve_sample(sample,stage.reads,buffers,users,memory));
    return views;
}

static void rejects(std::string_view reason, auto operation) {
    try { operation(); }
    catch (const Error& error) {
        check(reason == error.reason);
        return;
    }
    throw std::runtime_error("accepted missing or invalid filtered resource");
}

int main() {
    // Generated WQM terminal filter. First implicit sample uses a table,
    // second uses direct user descriptors. Move only the two scalar loads
    // and their wait across the filter to distinguish unconditional reads.
    constexpr Word none = 0x85ea807e; // saved EXEC & ~EXEC
    constexpr Word all = 0x89ea6a6a;  // saved EXEC & ~(VCC ^ VCC)
    constexpr Word varying = 0x7d840680;
    const Word table[]{0xf40c1808,0xfa000000,0xf4081408,0xfa000020,0xbf8cc07f};
    auto code = [&](Word vote, bool before) {
        std::vector<Word> words{0xbefc0312,0xbe98047e,0xbefe0a7e,0x7d840480,vote,
            0x8a986a18,0xbf84000e,0xbefe0a18,
            0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,
            0xf0800108,0x02980206,0xf0800108,0x00400306,0xbf8c3f70,0xbefe0418,
            0xf800180f,0x03020302,0xbf810000,0xbefe0480,0xf8001c00,0,0xbf810000};
        if (!before) words[6] += std::size(table);
        words.insert(words.begin()+(before ? 0 : 8),std::begin(table),std::end(table));
        return words;
    };
    auto lower = [](const auto& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
    };
    auto invalid = [&](const auto& words, std::string_view reason) {
        try { lower(words); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains(reason));
            return;
        }
        throw std::runtime_error("accepted unproven filtered sample");
    };

    const auto off = lower(code(none,false));
    check(off.reads.empty() && off.samples.empty() && off.buffers.empty() &&
          !off.source.contains(".sample(") && !off.source.contains("[[texture(") &&
          !off.source.contains("[[sampler(") && off.source.contains("discard_fragment"));
    check(resolve(off,{},{}).empty());

    // No local lane vote proves that other lanes or other waves skip.
    // A live terminal region also lacks support for new table reads.
    PixelCoverage coverage;
    using Activity = PixelCoverage::Activity;
    coverage.filter_wave({"true",false}); // local bit only
    check(coverage.wave == Activity::unresolved);
    coverage.filter_wave({"predicate",true}); // uniform but unknown at bind time
    check(coverage.wave == Activity::unresolved);
    coverage.filter_wave({"false",true});
    check(coverage.wave == Activity::active);
    coverage.second_quad_filter = true;
    coverage.filter_wave({"varying",false});
    check(coverage.wave == Activity::unresolved);
    coverage.filter_wave({"true",true});
    check(coverage.wave == Activity::inactive);
    invalid(code(varying,false),"unproven pixel scalar read path");
    invalid(code(all,false),"unproven pixel scalar read path");
    invalid(code(varying,true),"at byte 68");
    auto missing = code(all,true);
    missing[5+7] = 0xbefe0418; // exact restore loses quad helpers
    invalid(missing,"at byte 40");
    missing = code(all,true);
    missing[5+16] |= 1; // second result still pending at export
    invalid(missing,"at byte 92");

    const auto early = lower(code(none,true));
    check(early.reads.size() == 2 && early.samples.empty());
    const auto on = lower(code(all,true));
    check(on.reads.size() == 2 && on.samples.size() == 2 &&
          on.samples[0] == Sample{{0,0},{1,0}} && on.samples[1] == Sample{{-1,0},{-1,8}} &&
          on.source.find("image0.sample") < on.source.find("image1.sample") &&
          on.source.find("image1.sample") < on.source.find("discard_fragment"));

    std::array<Word,18> users{0x80,0x43800000,0x80004000,0x90000fac,63,0,0,0,0x92};
    users[16] = 0x1000;
    std::array<Word,12> descriptors{};
    std::copy_n(users.begin(),12,descriptors.begin());
    descriptors[0] = 0x90;
    std::array<uint8_t,512> direct{}, indirect{};
    direct[0] = 17;
    indirect[0] = 41;
    const Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(descriptors.data()),sizeof(descriptors)}},
        {0x8000,direct},{0x9000,indirect}};
    auto active = [&]{ return resolve(on,users,memory); };
    auto valid = [&] {
        auto views = active();
        check(views.size() == 2 && views[0].image.bytes[0] == 41 && views[1].image.bytes[0] == 17);
    };
    valid();
    rejects("missing_range",[&]{ resolve(early,users,{}); });
    check(resolve(early,users,std::span(memory).first(1)).empty());
    auto short_table = memory[0];
    short_table.data = short_table.data.first(32);
    rejects("missing_range",[&]{ resolve(early,users,{&short_table,1}); });
    check(resolve(off,users,{&short_table,1}).empty());
    auto short_image = memory[2];
    short_image.data = short_image.data.first(511);
    const Snapshot truncated[]{memory[0],memory[1],short_image};
    rejects("missing_range",[&]{ resolve(on,users,truncated); });
    rejects("missing_range",[&]{ resolve(on,users,std::span(memory).first(2)); });
    descriptors[8] ^= 1;
    rejects("unsupported_sampler",active);
    descriptors[8] ^= 1;
    descriptors[3] = 0;
    rejects("unsupported_image",active);
    descriptors[3] = users[3];
    users[8] ^= 1;
    rejects("unsupported_sampler",active);
    users[8] ^= 1;
    users[0] = 0; // direct image now points outside every snapshot
    rejects("missing_range",active);
    users[0] = 0x80;
    users[16] = 0;
    rejects("invalid_scalar_pointer",active);
    check(resolve(off,users,{}).empty());
    users[16] = 0x1000;
    valid();
}
