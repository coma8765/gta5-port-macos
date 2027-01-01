// Generated primitive controls for #2443. A raw pointer supplies exact
// subspans, even when a later read starts just past the conditional word.
#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f;
const Code prefix{
    0x871cff03,255,0x939dff03,0x80008,0x8f1e8c1d,0x887c1c1e,0xbf900009,
    0x819e1dc0,0x90fe1ec1,0xf8000941,0,0xbf8cff0f,0x819e1cc0,0x90fe1ec1,
    0xf400070b,0xfa000000, // raw [0,4) via s22:23
    0xf42007c6,0xfa0001ac,drain, // count into s31
    0x7e0e0305,0xbf08801f,0x7e0c0305}; // count > 0, v6 = id
const Code arm{
    0xf4000f8b,0xfa000010,drain, // s62 at +16
    0x9383ff3e,0x000c000e,       // independent bits 14..25
    0x876b9f3e,0x8f6a846b,       // table offset = low five bits * 16
    0xf4080e0a,0xd4000000,drain, // s20:21 + VCC_LO -> s56:59
    0x7e0c023b,0x7e0e0203};
const Code suffix{
    0xf4040e0b,0xfa000004,0xf4000e8b,0xfa000014,drain, // [4,12), [20,24)
    0xf80008cf,0x07060706,0xbf810000};

void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("raw word control at line " + std::to_string(at.line()));
}

Code program(const Code& body, bool branch) {
    auto code = prefix;
    if (branch) code.push_back(0xbf840000u | Word(body.size()));
    code.insert(code.end(),body.begin(),body.end());
    code.insert(code.end(),suffix.begin(),suffix.end());
    return code;
}

MetalStage lower(const Code& code) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

void reject(const Code& code, unsigned index) {
    try { (void)lower(code); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(4*index) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unproven raw read");
}
}

int main() {
    const auto bypass = lower(program({0x7e0c0308},true));
    const auto direct = lower(program(arm,false));
    reject(program(arm,true),prefix.size()+1);
    check(bypass.source.contains("(b4[107] > 0u) ? r2 : r1") && bypass.reads.size() == 4);
    check(direct.source.contains("(b0[0] >> 14u) & 4095u") && direct.source.contains("b12[3]"));
    const auto& reads = direct.reads;
    check(reads.size() == 6 && reads[1].prefix() && reads[1].sgpr == 4 &&
          reads[1].offset == 428 && reads[1].bytes == 4);
    auto raw = [](const Read& r, unsigned offset, unsigned bytes) {
        check(r.raw && r.parent == -1 && r.sgpr == 14 && !r.soffset &&
              r.offset == offset && r.bytes == bytes);
    };
    raw(bypass.reads[0],0,4);
    raw(bypass.reads[2],4,8);
    raw(bypass.reads[3],20,4);
    raw(reads[2],16,4);
    check(reads[3].raw && reads[3].sgpr == 12 && reads[3].parent == -1 &&
          reads[3].soffset && !reads[3].offset && reads[3].bytes == 16);

    for (Word wait : {0xbf8c3f70u,drain | 0x100u}) {
        auto code = program(arm,false);
        code[18] = wait; // pending count
        reject(code,20);
        for (unsigned i : {2u,9u}) {
            auto body = arm;
            body[i] = wait;
            reject(program(body,false),prefix.size()+i+1);
        }
    }
    for (unsigned reg : {20u,21u,22u,23u}) {
        auto body = arm;
        body.insert(body.begin(),0xbe800380u | (reg << 16));
        reject(program(body,false),prefix.size() + (reg < 22 ? 8 : 1));
    }
    auto leak = program({0x7e0c0308},true);
    leak.insert(leak.begin()+prefix.size()+2,0x7e0c023e); // undefined s62 at join
    reject(leak,prefix.size()+2);

    std::array<Word,16> users{};
    users[4] = 0x1000;
    users[5] = 16u << 16;
    users[6] = 27;
    users[7] = 0x4dfac;
    users[12] = 0x2000;
    users[14] = 0x3000;
    std::array<Word,108> counts{};
    std::array<uint8_t,12> head{};
    std::array<uint8_t,4> tail{};
    std::array<uint8_t,16> table{};
    Word packed{};
    Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(counts.data()),sizeof(counts)}},
        {0x3000,head},{0x3014,tail},
        {0x3010,{reinterpret_cast<const uint8_t*>(&packed),sizeof(packed)}},
        {0x2000,table}};
    auto missing = [&](std::span<const Snapshot> data, uint64_t address, unsigned size) {
        try { (void)archive_graphics::bind(reads,users,data); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range" && e.address == address && e.bytes == size);
            return;
        }
        throw std::runtime_error("accepted missing raw range");
    };
    // With count zero the common requests need neither private span.
    const auto common = std::span(memory).first(3);
    check(archive_graphics::bind(bypass.reads,users,common).size() == 4);
    counts.back() = 1;
    missing(common,0x3010,4);
    auto short_word = std::to_array(memory);
    short_word[3].data = memory[3].data.first(3);
    missing(short_word,0x3010,4);
    for (Word index : {0u,1u,31u}) {
        packed = (0xabcu << 14) | index;
        const auto address = 0x2000 + 16*index;
        if (index) missing(memory,address,16); // previous selection is stale
        memory[4].address = address;
        auto truncated = std::to_array(memory);
        truncated[4].data = memory[4].data.first(15);
        missing(truncated,address,16);
        const auto buffers = archive_graphics::bind(reads,users,memory);
        check(buffers.size() == 6 && resolve_word(reads[3].soffset,reads,buffers,users) == 16*index);
    }
}
