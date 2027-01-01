#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("taken vote mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& words, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request);
}

static void reject(const Code& words, unsigned pc, std::string_view reason,
                   const PixelRequest& request = {}) {
    try { lower(words,request); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (message.contains(reason) && (message.ends_with(where) || message.contains(where+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe taken word");
}

static void exercise(bool copy) {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    // The entry sample writes v4. Fallthrough waits and replaces v4
    // or v2. The taken arm starts from the entry queue in either case.
    Code code{
        0xf424080e,0xfa000008,lgkm,       // s28 prefix ends at 16
        0xf4201a8c,0xfa000004,lgkm,       // s24 word into VCC low
        0x7c0900f9,0x8686006a,            // VCC low > 0, writing VCC
        0x7e0c02f0,0x7e0e02f0,0xf09c0108,0x00a20406,
        0xbf860003,vm,copy ? 0x7e040281u : 0x7e080281u,0xbf820000};
    if (copy) code.insert(code.end(),{vm,0x7e040304}); // v2 = entry v4
    const unsigned load = code.size();
    code.insert(code.end(),{
        0xf420020e,0xfa000020,lgkm,       // s8 = [32,36), taken only
        0x7c0300f9,0x86860008,0xbf860000, // s8 < 0
        0xf09c0108,0x00800206});          // second sample -> v2
    if (!copy) code.push_back(vm | 1u);
    const unsigned use = code.size();
    code.insert(code.end(),{0x7e000304,vm,0x7e020302,0x7e080208});
    const unsigned join = code.size();
    code[15] += join-16;
    code[load+5] += join-load-6;
    if (!copy) code.push_back(vm);
    code.insert(code.end(),{0xf800180f,copy ? 0x02040204u : 0x04040404u,0xbf810000});
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(code,4*load,unknown);

    // A separately retained scalar vote can be specialized and rechecked
    // by the existing binding path. Merely having a uniform VCC is weaker.
    auto retained = code;
    retained[3] = 0xf4200a0c;
    retained[7] = 0x86860028;
    reject(retained,4*load,unknown);
    PixelRequest request;
    request.users.resize(32);
    for (unsigned base : {24u,28u}) {
        request.users[base] = base == 24 ? 0x1000 : 0x2000;
        request.users[base+1] = 16u<<16;
        request.users[base+2] = 3;
        request.users[base+3] = 0x4dfac;
    }
    std::array<Word,4> vote{0,0x3f800000};
    std::array<uint8_t,36> payload{};
    Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(vote.data()),sizeof(vote)}},
                      {0x2000,std::span(payload).first(16)}};
    request.memory = memory;
    const auto fall = lower(retained,request);
    check(fall.specialized() && fall.reads.size() == 2 && fall.samples.size() == 1);
    check(fall.source.contains(copy ? "uint4(as_type<uint>(texel40.x), r56,"
                                    : "uint4(r56, r56, r56, r56)"));
    auto bind_stage = [&](const PixelStage& stage) {
        return archive_graphics::bind(stage.reads,request.users,request.memory);
    };
    auto invalid = [&](const PixelStage& stage, std::string_view reason) {
        try { bind_stage(stage); }
        catch (const Error& error) { check(reason == error.reason); return; }
        throw std::runtime_error("accepted invalid vote binding");
    };
    const auto prefix = bind_stage(fall);
    const auto slot = std::ranges::find(prefix,fall.reads[0].slot,&Bound::slot);
    check(prefix.size() == 2 && slot != prefix.end() && slot->data.size() == 16);
    vote[1] = 0;
    invalid(fall,"stale_scalar_predicate");
    const auto taken = lower(retained,request);
    check(taken.specialized() && taken.reads.size() == 3 && taken.samples.size() == 2 &&
          taken.reads[2].sgpr == 28 && taken.reads[2].offset == 32 &&
          taken.reads[2].bytes == 4 && taken.reads[2].slot == taken.reads[0].slot);
    // Neither the fallthrough-only write nor its wait may reach this join.
    check(!taken.source.contains("uint r56 ="));
    if (copy) {
        check(taken.source.contains("r68 = as_type<uint>(texel40.x)") &&
              taken.source.contains("join120_2 = p84 ? as_type<uint>(texel96.x) : r68;") &&
              taken.source.contains("join120_4 = p84 ? r116 : as_type<uint>(texel40.x);"));
    } else {
        check(taken.source.contains("join116_4 = p76 ? r112 : as_type<uint>(texel40.x);"));
    }
    invalid(taken,"missing_range");
    memory[1].data = std::span(payload).first(35);
    invalid(taken,"missing_range");
    memory[1].data = payload;
    check(bind_stage(taken).size() == 2);
    // An available payload alone cannot establish the original vote.
    reject(code,4*load,unknown,request);
    vote[1] = 0x3f800000;
    invalid(taken,"stale_scalar_predicate");
    vote[1] = 0;

    auto bad = retained;
    bad[5] |= 0x100;
    reject(bad,24,"scalar dataflow",request);
    bad = retained;
    bad[load+2] |= 0x100;
    reject(bad,4*(load+3),"scalar dataflow",request);
    bad = retained;
    bad[use+1] |= 1;
    reject(bad,4*(use+2),"",request);
    bad = retained;
    if (copy) bad[16] |= 1;
    else bad[use-1] |= 2;
    reject(bad,4*(copy ? 17 : use),"",request);
}

int main() {
    exercise(false);
    exercise(true);
}
