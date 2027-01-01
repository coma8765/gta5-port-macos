#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("descriptor schedule mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view why = "unproven pixel scalar read path") {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto where = " at byte " + std::to_string(pc);
        if (message.starts_with(why) && (message.ends_with(where) || message.contains(where+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe descriptor schedule");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

enum class Schedule { word, word_and_eight, image_first, image_last };

static void exercise(Schedule schedule) {
    constexpr Word drain = 0xbf8cc07f, vm = 0xbf8c3f70;
    const bool image = schedule == Schedule::image_first || schedule == Schedule::image_last;
    const unsigned offset = image ? 368 : 160;
    const unsigned parent = image ? (schedule == Schedule::image_first ? 76 : 72) : 84;
    // The only mandatory child is [2104,2112). Its exact upload cannot
    // authorize a lower address, a higher word or a separate image table.
    Code code{
        0xf408080e,0xfa000000 | offset,drain,
        0xf4240910,0xfa000838,drain,
        0x7e000224,0x7e020225,0x7e040281,0x7c080080,
        0xbe98246a,0xbf880000,
        0xf408000e | (parent<<6),0xfa000000 | offset};
    // An early sample consumes s16:23 before the child replaces it.
    // A late sample needs its own intact image in s48:55.
    const bool early = schedule == Schedule::image_first;
    if (image) code.insert(code.end(),{early ? 0xf40c040eu : 0xf40c0c0eu,0xfa000020});
    else code.push_back(0x7e020f02); // v1 = cvt_u32(v2)
    const unsigned wait = code.size();
    code.push_back(drain);
    const Code sample{0xf09c0108,early ? 0x00440400u : 0x004c0400u}; // s8 sampler
    if (early) code.insert(code.end(),sample.begin(),sample.end());
    const unsigned child = code.size();
    if (image) code.insert(code.end(),{0xf42c0400 | (parent/2),0xfa000810});
    else {
        code.insert(code.end(),{0xf4201aea,0xfa0008f4}); // s84 -> VCC high
        if (schedule == Schedule::word_and_eight) code.insert(code.end(),{0xf42c0a2a,0xfa000410});
    }
    const unsigned retire = code.size();
    code.insert(code.end(),{drain,image ? 0x7e000210u : 0x7e00026bu});
    if (schedule == Schedule::image_last) code.insert(code.end(),sample.begin(),sample.end());
    if (image) code.insert(code.end(),{vm,0x7e020304});
    code[11] += code.size()-12;
    code.insert(code.end(),{0xbefe0418,0xf800180f,0x01000100,0xbf810000});
    reject(code,image ? 48 : child*4);
    auto empty = code;
    empty[10] = 0xbe982480;
    const auto skipped = lower(empty);
    check(skipped.reads.size() == 2 && skipped.samples.empty());
    auto full = code;
    full[10] = 0xbe98247e;
    const auto active = lower(full);
    const auto& reads = active.reads;
    check(reads.size() == (schedule == Schedule::word ? 4 : 5));
    check(reads[0].raw && reads[0].sgpr == 28 && reads[0].offset == offset && reads[0].bytes == 16 &&
          reads[1].parent == 0 && reads[1].offset == 2104 && reads[1].bytes == 8 &&
          reads[2].slot == reads[0].slot && reads.back().parent == 2);
    check(active.samples.size() == unsigned(image));
    auto bad = full;
    bad[retire] |= 0x100;
    reject(bad,4*(retire+1),"unsupported pixel scalar dataflow");
    bad = full;
    bad[wait] |= 0x100;
    if (early)
        reject(bad,4*(wait+1),"unresolved or modified image descriptor");
    else reject(bad,4*child,"unsupported pixel scalar dataflow");

    std::array<Word,30> users{};
    users[28] = 0x1000;
    users[8] = 0x92;
    std::array<Word,4> descriptor{0x3000,16u<<16,144,0x4dfac};
    const std::array<Word,8> view{0x90,0x43800000,0x80004000,0x90000fac,63};
    std::array<uint8_t,8> prior{};
    std::array<uint8_t,4> word{};
    std::array<uint8_t,32> payload{};
    std::array<uint8_t,512> pixels{42};
    std::vector<Snapshot> memory{{0x1000+offset,bytes(descriptor)},{0x3000+2104,prior}};
    check(archive_graphics::bind(skipped.reads,users,memory).size() == 2);
    if (image) {
        check(reads[3].raw && reads[3].offset == 32 && reads[3].bytes == 32 &&
              reads[4].offset == 2064 && reads[4].bytes == 32);
        memory.push_back({0x1020,bytes(view)});
        memory.push_back({0x3000+2064,payload});
        memory.push_back({0x9000,pixels});
    } else {
        check(reads[3].parent == 2 && reads[3].offset == 2292 && reads[3].bytes == 4);
        memory.push_back({0x3000+2292,word});
        if (schedule == Schedule::word_and_eight) {
            check(reads[4].offset == 1040 && reads[4].bytes == 32);
            memory.push_back({0x3000+1040,payload});
        }
    }
    auto resolve = [&] {
        const auto bound = archive_graphics::bind(reads,users,memory);
        check(bound.size()+1 == reads.size());
        if (image) check(resolve_sample(active.samples.front(),reads,bound,users,memory).image.bytes[0] == 42);
    };
    resolve();
    for (auto& span : memory) {
        const auto saved = span.data;
        span.data = saved.first(saved.size()-1);
        try { resolve(); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        span.data = saved;
    }
    if (schedule == Schedule::word) {
        // Keep the conversion and consume the descriptor itself in the arm.
        auto local = code;
        local.erase(local.begin()+child,local.begin()+retire+2);
        local.insert(local.begin()+child,0x7e000254);
        local[11] = 0xbf880000 | (child+1-12);
        const auto stage = lower(local);
        check(stage.reads.size() == 3 && stage.reads[2].slot == stage.reads[0].slot &&
              stage.source.contains("join") && stage.source.contains("4294967296.0f"));
        for (auto [index,value] : {std::pair{13u,0xfa0000b0u}, // adjacent parent
                                   {14u,0x7e020e54u}, // scalar source in pending descriptor
                                   {wait,drain | 0x100}, {wait,vm}, {child+1,0xbefe041au}}) {
            bad = local;
            bad[index] = value;
            if (index == child+1) reject(bad,44,"unsupported pixel operation");
            else reject(bad,48);
        }
        bad = local;
        bad.insert(bad.begin()+wait,0x7e020f02);
        ++bad[11];
        reject(bad,48); // no open-ended search for a later drain
        bad = local;
        bad[12] = 0xf408150a; // same offset through s20:21 has no mandatory owner
        reject(bad,48);
        bad = local;
        bad.insert(bad.begin()+child+2,0x7e000254);
        reject(bad,4*(child+2),"unsupported pixel scalar dataflow");
    }
}

int main() {
    for (auto schedule : {Schedule::word, Schedule::word_and_eight,
                          Schedule::image_first, Schedule::image_last}) exercise(schedule);
}
