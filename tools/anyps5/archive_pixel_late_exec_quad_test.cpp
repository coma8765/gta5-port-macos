#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("late EXEC quad mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (message.contains(reason) && (message.ends_with(where) || message.contains(where+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe late EXEC load");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

static void exercise(unsigned width, Word load) {
    constexpr Word wait = 0xbf8cc07f;
    constexpr auto unknown = "unproven pixel scalar read path";
    // A mandatory high pair gives no ownership of lower indirect bytes.
    // Insert an independent move between the reload and its drain.
    Code code{
        0xf408080e,0xfa000010,wait,      // s32:35 via s28:29
        0xf4240910,0xfa000020,wait,      // s36:37 from [32,40)
        0x7e000224,0x7c0800f2,           // v0 = s36, compare
        0xbe98246a,0xbf880000,0x7e020280,
        0xf408000e,0xfa000010,0x7e040280,wait,
        load,0xfa000008,wait};           // child into s4 onwards
    for (unsigned n = 0; n < width; ++n) code.push_back(0x7e000204+n);
    code[9] += code.size()-10;
    code.insert(code.end(),{0xbefe0418,0xf800180f,0x00000000,0xbf810000});
    reject(code,44,unknown);
    auto adjacent = code;
    adjacent[12] += 16;
    reject(adjacent,44,unknown);

    // Isolate the missing child proof with an immediately drained parent.
    auto immediate = code;
    immediate.erase(immediate.begin()+13);
    --immediate[9];
    reject(immediate,56,unknown);
    immediate[12] += 16;
    reject(immediate,44,unknown);

    adjacent[8] = 0xbe98247e;
    const auto distinct = lower(adjacent);
    check(distinct.reads.size() == 4 && distinct.reads[2].slot != distinct.reads[0].slot &&
          distinct.reads[2].offset == 32 && distinct.reads[3].parent == 2);
    adjacent[8] = 0xbe982480;
    check(lower(adjacent).reads.size() == 2);

    code[8] = 0xbe982480; // empty EXEC
    const auto skip = lower(code);
    check(skip.reads.size() == 2 && skip.reads[1].offset == 32);
    code[8] = 0xbe98247e; // full EXEC
    const auto live = lower(code);
    check(live.reads.size() == 4 && live.reads[0].slot == live.reads[2].slot &&
          live.reads[3].parent == 2 && live.reads[3].offset == 8 &&
          live.reads[3].bytes == 4*width && live.reads[3].slot != live.reads[1].slot);
    auto bad = code;
    bad[14] |= 0x100;
    reject(bad,60,"scalar dataflow");
    for (unsigned n = 0; n < width; ++n) {
        check(live.source.contains("r" + std::to_string(72+4*n) + " = b" +
                                   std::to_string(live.reads[3].slot) + "[" + std::to_string(n) + "]"));
        // A use after restore sees the child only on known fallthrough.
        auto joined = code;
        joined.insert(joined.end()-3,0x7e000204+n);
        const auto use = "r" + std::to_string(76+4*width) + " = ";
        check(lower(joined).source.contains(use + "b" + std::to_string(live.reads[3].slot) +
                                           "[" + std::to_string(n) + "]"));
        joined[8] = 0xbe982480;
        check(lower(joined).source.contains(use + "user_data[" + std::to_string(4+n) + "]"));
        bad = code;
        bad[17] |= 0x100;
        bad[18] += n;
        reject(bad,72,"scalar dataflow");
    }

    std::array<Word,30> users{};
    users[28] = 0x1000;
    const std::array<Word,4> descriptor{0x2000,16u<<16,3,0x4dfac}, data{1,2,3,4};
    Snapshot memory[]{{0x1010,bytes(descriptor)},{0x2020,bytes(data).first(8)},
                      {0x2008,bytes(data).first(4*width)}};
    check(archive_graphics::bind(skip.reads,users,std::span(memory).first(2)).size() == 2);
    check(archive_graphics::bind(live.reads,users,memory).size() == 3);
    memory[2].data = bytes(data).first(4*width-1);
    try { archive_graphics::bind(live.reads,users,memory); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
    throw std::runtime_error("accepted a short indirect child");
}

int main() {
    exercise(1,0xf4200100);
    exercise(2,0xf4240100);
    exercise(4,0xf4280100);
}
