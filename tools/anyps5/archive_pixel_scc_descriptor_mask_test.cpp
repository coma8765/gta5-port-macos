#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f, vm = 0xbf8c3f70;
constexpr auto unproven = "unproven pixel scalar read path";

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("SCC descriptor mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code, const PixelRequest& draw = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw);
}

static void reject(const Code& code, unsigned pc, std::string_view reason = {}, const PixelRequest& draw = {}) {
    try { lower(code,draw); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message(e.what());
        if ((!message.ends_with(where) && !message.contains(where+" ")) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unproven descriptor");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

static void invalid(auto resolve, std::string_view why = "missing_range") {
    try { resolve(); }
    catch (const Error& e) { check(e.reason == why); return; }
    throw std::runtime_error("accepted invalid binding");
}

static void sampler(bool direct_first) {
    // A retired, uniform buffer word permits draw specialization. Replace
    // its vote with a position comparison below to remove that proof.
    Code code{
        0xf4200a06,0xfa000004,drain,0xbefc031e,0xbe98047e,0xbefe0a7e,
        0x7c0900f9,0x86860028,0x8a986a18,0xbf840000,0xbefe0a18,
        0xf408140e,0xfa000010, // s80:83, via s28:29
        0xc8200000,0xc8240100,0xc8210001,0xc8250101};
    const Code direct{0xf0800108,0x00400308}, table{0xf0800708,0x02840408};
    if (direct_first) code.insert(code.end(),direct.begin(),direct.end());
    const unsigned wait = code.size();
    code.push_back(drain);
    code.insert(code.end(),table.begin(),table.end());
    if (!direct_first) code.insert(code.end(),direct.begin(),direct.end());
    code.insert(code.end(),{vm+1,direct_first ? 0x7e140303u : 0x7e140304u,vm,
                            0x7e040304,0x7e160305,0x7e180306,0xbefe0418,
                            0xf800180f,0x03020302,0xbf810000});
    code[9] += code.size()-10;
    code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});

    PixelRequest draw;
    auto& users = draw.users;
    users = {0x80,0x43800000,0x80004000,0x90000fac,63,0,0,0,0x92,0,0,0,
             0x2000,16u<<16,1,0x4dfac};
    std::array<Word,4> vote{0,0x3f800000}, descriptor{0x92};
    std::array<uint8_t,512> first{11}, second{22};
    Snapshot memory[]{{0x2000,bytes(vote)},{0x1010,bytes(descriptor)},{0x8000,first},{0x9000,second}};
    draw.memory = std::span(memory).first(1);
    const auto off = lower(code,draw);
    check(off.specialized() && off.reads.size() == 1 && off.samples.empty() &&
          off.source.contains("discard_fragment") && !off.source.contains(".sample("));
    check(archive_graphics::bind(off.reads,users,draw.memory).size() == 1);

    vote[1] = 0;
    invalid([&]{ archive_graphics::bind(off.reads,users,draw.memory); },"stale_scalar_predicate");
    users.insert(users.end(),{0x90,0x43800000,0x80004000,0x90000fac,63,0,0,0,0,0,0,0,0x1000,0});
    draw.memory = memory;
    const auto on = lower(code,draw);
    check(on.specialized() && on.reads.size() == 2 && on.samples.size() == 2);
    const auto& read = on.reads[1];
    check(read.raw && read.sgpr == 28 && read.offset == 16 && read.bytes == 16);
    auto resolve = [&] {
        auto bound = archive_graphics::bind(on.reads,users,draw.memory);
        for (unsigned i = 0; i < 2; ++i) {
            const bool indirect = i == unsigned(direct_first);
            check(on.samples[i] == (indirect ? Sample{{-1,16},{1,0}} : Sample{{-1,0},{-1,8}}));
            auto view = resolve_sample(on.samples[i],on.reads,bound,users,draw.memory);
            check(view.image.bytes[0] == (indirect ? 22 : 11));
        }
    };
    resolve();
    for (auto& range : std::span(memory).subspan(1)) {
        auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        invalid(resolve);
        range.data = saved;
    }
    descriptor[0] ^= 1;
    invalid(resolve,"unsupported_sampler");
    descriptor[0] ^= 1;

    auto bad = code;
    bad.insert(bad.begin()+8,0x7d840480);
    reject(bad,48,unproven,draw);
    bad = code;
    bad[wait] |= 0x100;
    reject(bad,4*(wait+1),{},draw);
    bad = code;
    bad[23] = direct_first ? 0x7e140304 : 0x7e140303; // second sample still pending
    reject(bad,92,{},draw);
    bad = code;
    bad[24] = vm+1;
    reject(bad,direct_first ? 100 : 116,{},draw);
}

// Compare three programs. Only the unconditional variant requires both
// the adjacent table entry and its child. A direct buffer at the same
// child offset cannot substitute for the indirect descriptor.
static void dual_exit() {
    const Code setup{
        0xf4080808,0xfa000000,drain,    // first table entry -> s32:35
        0xf4280a10,0xfa000000,          // first child -> s40:43
        0xf4280b04,0xfa000030,drain};   // direct s8 prefix through byte 64
    const Code requests{
        0xf4080808,0xfa000010,drain,    // adjacent entry replaces s32:35
        0xf4280c10,0xfa000010,          // indirect child -> s48:51
        0xf4280d04,0xfa000010,drain};   // direct quad -> s52:55
    const Code filters{
        0xbefc0314,0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a966a7e,0xbf840000,0xbefe0416,
        0x7c020a80,0x8a966a16,0xbf840000,0xbefe0416};
    auto program = [&](bool mandatory, bool optional) {
        Code code = setup;
        if (mandatory) code.insert(code.end(),requests.begin(),requests.end());
        const unsigned start = code.size();
        code.insert(code.end(),filters.begin(),filters.end());
        if (optional) code.insert(code.end(),requests.begin(),requests.end());
        const Word src = mandatory || optional ? 48 : 40;
        for (Word n = 0; n < 3; ++n)
            code.push_back(0x7e000200u | (n << 17) | (src+n));
        code.insert(code.end(),{0xf800180f,0x02020100,0xbf810000});
        for (unsigned edge : {start+7,start+11}) code[edge] += code.size()-edge-1;
        code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
        return code;
    };
    auto guarded = program(false,true);
    reject(guarded,84,unproven);
    const auto common = lower(program(false,false));
    const auto unconditional = program(true,false);
    const auto all = lower(unconditional);
    check(common.reads.size() == 3 && all.reads.size() == 6);
    check(all.reads[0].slot != all.reads[3].slot && all.reads[1].parent == 0 &&
          all.reads[4].parent == 3 && all.reads[4].bytes == 16 && all.reads[4].offset == 16 &&
          all.reads[5].prefix() && all.reads[5].slot == all.reads[2].slot &&
          all.reads[4].slot != all.reads[5].slot);
    check(common.source.contains("p56 = !(p52);") && common.source.contains("p72 = p56 && !(p68);") &&
          common.source.contains("if (!p72) discard_fragment();"));
    for (unsigned covered = 1; covered < 16; ++covered)
        for (unsigned a = 0; a < 16; ++a)
            for (unsigned b = 0; b < 16; ++b) {
                const unsigned first = covered & ~a;
                const unsigned second = first ? first & ~(b & first) : 0;
                unsigned kept = 0;
                for (unsigned lane : {1u,2u,4u,8u})
                    if ((covered & lane) && !(a & lane) && !(b & lane)) kept |= lane;
                check(second == kept);
            }

    auto bad = unconditional;
    bad[10] |= 0x100;
    reject(bad,44,"scalar dataflow");
    bad = unconditional;
    bad[15] |= 0x100;
    reject(bad,116,"scalar dataflow");
    bad = unconditional;
    bad.insert(bad.begin()+11,0xbea10380);
    reject(bad,48,"scalar dataflow");
    bad = program(false,false);
    --bad[19]; // second edge misses the disabled export
    reject(bad,72);
    bad = program(false,false);
    bad[18] = 0x8a966a7e; // recomputed from EXEC instead of the required pair
    reject(bad,76);

    std::array<Word,18> users{};
    users[8] = 0x3000;
    users[9] = 16u<<16;
    users[10] = 4;
    users[11] = 0x4dfac;
    users[16] = 0x1000;
    const std::array<Word,4> first{0x2000,16u<<16,1,0x4dfac}, quad{1,2,3,4};
    std::array<Word,4> second{0x4000,16u<<16,2,0x4dfac};
    std::array<uint8_t,64> direct{};
    Snapshot memory[]{{0x1000,bytes(first)},{0x2000,bytes(quad)},{0x3000,direct},
                      {0x1010,bytes(second)},{0x4010,bytes(quad)}};
    check(archive_graphics::bind(common.reads,users,std::span(memory).first(3)).size() == 3);
    auto resolve = [&]{ return archive_graphics::bind(all.reads,users,memory); };
    check(resolve().size() == 5);
    for (auto& range : std::span(memory).subspan(3)) {
        auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        invalid(resolve);
        range.data = saved;
    }
    --second[2];
    invalid(resolve,"buffer_bounds");
    ++second[2];
    second[0] = 0x5000;
    invalid(resolve);
}

int main() {
    sampler(false);
    sampler(true);
    dual_exit();
}
