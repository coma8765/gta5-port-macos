// Standalone CPU checks. No draw capture or GPU required.
#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
constexpr Word wait0 = 0xbf8cc07f, mov = 0x7e000305;

void require(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("entry pair mismatch at line "+std::to_string(at.line()));
}

struct Fixture {
    WordBuffer shader{0x8000,{
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1}};
    std::array<Word,32> users{};
    std::array<Word,460> payload{};
    Snapshot memory{0x1000,{reinterpret_cast<const uint8_t*>(payload.data()),sizeof(payload)}};
    auto snapshots() const { return std::span(&memory,1); }
    Fixture(unsigned slot) {
        const Word desc[]{0x1000,16u<<16,115,0x4dfac};
        std::copy_n(desc,4,users.begin()+slot);
    }
    MetalStage run() {
        VertexState draw{.base=shader.address,.users=users,.memory=snapshots(),.vertex_count=2};
        MetalStage result;
        draw.with_linked_pairs(shader,[&](const MetalStage& stage,std::span<const Bound> bound) {
            require(bound.size()==1);
            result = stage;
        });
        return result;
    }
    void bad(size_t index, Word value) {
        auto& w = shader.words.at(index);
        const auto old = w;
        w = value;
        try { run(); }
        catch (const std::runtime_error& e) {
            w = old;
            if (!std::string_view(e.what()).contains("at byte")) throw;
            return;
        }
        throw std::runtime_error("accepted mutation "+std::to_string(index));
    }
};

void rejects(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& e) { require(reason == e.reason); return; }
    throw std::runtime_error("expected binding rejection");
}

void vote(unsigned base, bool longer) {
    Fixture f(base-8);
    auto& c = f.shader.words;
    const unsigned p = c.size()+39, join = p+(longer ? 43 : 41);
    c.insert(c.end(),{0xf4240400u | base>>1,0xfa0006e8});
    c.resize(p-31,mov);
    c.insert(c.end(),{wait0,0x7c0900f9,0x86860010});
    c.resize(p-1,mov);
    c.insert(c.end(),{longer ? 0xbf86002bu : 0xbf860029u,
        0xf4241a80u | base>>1,0xfa000710,0xf4280000u | base>>1,0xfa000720,wait0,
        0x10040a6a,0x10060a6b,0x7e020302});
    c.resize(p+27,mov);
    // Two supported planar samples stand in for the unproved cube operations.
    c.insert(c.end(),{0xf09c0708,0x01020a00,0xf09c0708,0x01020d00,0xbf8c3f70});
    c.resize(join,mov);
    c.insert(c.end(),{0xf80008cf,0x05050505,0xbf810000});
    auto& bits = f.payload[0x6e8/4];
    auto rebind = [&](const MetalStage& s) { return archive_graphics::bind(s.reads,f.users,f.snapshots()); };
    f.memory.data=f.memory.data.first(0x6f0);
    auto off=f.run();
    bool unlinked = false;
    try { vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(c)); }
    catch (const LoweringError&) { unlinked = true; }
    require(unlinked);
    require(off.reads.size()==1 && off.samples.empty() && off.reads[0].predicate &&
            !off.reads[0].predicate->expected);
    for (Word x : {0x80000000u,0x7fc00000u,0xbf800000u}) {
        bits=x;
        require(rebind(off).size()==1);
    }
    bits=1;
    rejects("stale_scalar_predicate",[&]{ rebind(off); });
    rejects("missing_range",[&]{ f.run(); });
    f.memory.data={reinterpret_cast<const uint8_t*>(f.payload.data()),sizeof(f.payload)};
    bits=0x3f800000;
    auto on=f.run();
    require(on.reads.size()==3 && on.reads[1].offset==0x710 && on.reads[1].bytes==8 &&
            on.reads[2].offset==0x720 && on.reads[2].bytes==16 && !on.samples.empty());
    auto wrong = on;
    wrong.reads[0].predicate->word=1;
    rejects("invalid_scalar_predicate",[&]{ rebind(wrong); });
    f.memory.data=f.memory.data.first(0x714);
    rejects("missing_range",[&]{ f.run(); });
    f.memory.data={reinterpret_cast<const uint8_t*>(f.payload.data()),sizeof(f.payload)};
    f.users[base-8+2]++;
    rejects("stale_scalar_predicate",[&]{ rebind(on); });
    f.users[base-8+2]--;
    bits=0;
    rejects("stale_scalar_predicate",[&]{ rebind(on); });
    for (Word x : {0u,0x3f800000u}) {
        bits=x;
        f.bad(p-31,wait0|256);
        f.bad(p-29,0x86860011);
        f.bad(p-2,0x7c020a80);
        f.bad(p,base == 24 ? 0xf4241a8e : 0xf4241a8c);
        f.bad(p+1,0xfa000714);
        f.bad(p+3,0xfa000724);
        f.bad(p+4,wait0|256);
        f.bad(p+31,0xbf8c3f71);
    }
}

unsigned exec_prefix(Fixture& f) {
    auto& c = f.shader.words;
    c.insert(c.end(),{0x7e040305,0x7e020305,0xf428070c,0xfa0006d0});
    const unsigned p = c.size()+27;
    c.resize(p-4,mov);
    c.insert(c.end(),{0x7c020480,0xbe84246a,0xbf880018,0x20020480,0xf4241a8c,0xfa0006e0});
    c.resize(p+9,mov);
    c.insert(c.end(),{wait0,0x10040a6a,0x10060a6b});
    c.resize(p+23,mov);
    c.insert(c.end(),{0xbefe0404,0xbe8603ff,0x3c23d70a,mov,mov,mov,mov,
        0xf424050c,0xfa0006e8,wait0});
    return p;
}

void exec_pair() {
    Fixture f(16);
    const auto p = exec_prefix(f);
    auto& c = f.shader.words;
    c.insert(c.end(),{0xf80008cf,0x05020502,0xbf810000});
    const auto s=f.run();
    require(s.reads.size()==2 && s.reads[0].offset==0x6d0 && s.reads[1].offset==0x6e8 &&
            s.source.contains("? b16[440]") && s.source.contains("? b16[441]"));
    f.bad(p-3,0xbe842406);
    f.bad(p,0xf4241a8e);
    f.bad(p+1,0xfa0006e4);
    f.bad(p+3,0x10040a6a);
    f.bad(p+4,0x10040a6b);
    f.bad(p+9,wait0|256);
    f.bad(p+23,0xbefe0406);
    f.bad(p+26,0x7e00021c); // prior x4 still pending on bypass
    f.bad(p+31,0xfa0006dc);
    f.bad(p+32,wait0|256);
    // As in the scheduled variant, VM(1) still owns v16:v17. The
    // LGKM-only drains must not release either of those destinations.
    c.insert(c.begin()+14,{0xe0042000,0x80021005});
    c.insert(c.end()-3,0xbf8c3f70);
    require(f.run().buffers.size()==1);
    f.bad(15,0x80021205);
    f.bad(p+28,0x7e000310);
    f.bad(p+29,0x7e000311);
    f.bad(c.size()-4,0xbf8c3f71);
    f.memory.data=f.memory.data.first(0x6e4);
    rejects("missing_range",[&]{ f.run(); });
}

void restored_vote() {
    Fixture f(16);
    auto& c = f.shader.words;
    exec_prefix(f);
    // Common pending XY survives EXECZ and both scalar drains.
    c.insert(c.begin()+14,{0xe0042000,0x80021005});
    const unsigned p = c.size()+36;
    c.insert(c.end(),{0x7e00021c,0x7e02021d,0x7e0e0305,0x7e100305,
                      mov,mov,0x7c0900f9,0x86860014});
    c.resize(p-22,mov);
    c.insert(c.end(),{0x7c080cf9,0x86268408});
    c.resize(p-13,mov);
    c.insert(c.end(),{0x7c080cf9,0x86268607});
    c.resize(p-1,mov);
    c.insert(c.end(),{0xbf860029,0xf4241a8c,0xfa000710,0xf428010c,0xfa000720,wait0,
                      0x10040a6a,0x10060a6b,0x7e020206});
    c.resize(p+27,mov);
    // Supported planar controls isolate the vote from cube lowering.
    c.insert(c.end(),{0xf09c0708,0x01020a00,0xf09c0708,0x01020d00,0xbf8c3f70});
    c.resize(p+41,mov);
    c.insert(c.end(),{0xe0042000,0x80021205,0xbf8c3f70,0x7e000310,0xf80008cf,0x05000500,0xbf810000});
    auto& bits = f.payload[0x6e8/4];
    auto rebind = [&](const MetalStage& s) { return archive_graphics::bind(s.reads,f.users,f.snapshots()); };
    const auto full = f.memory.data;
    f.memory.data=full.first(0x6f0);
    f.payload[0x6ec/4]=0x3f800000; // high word cannot supply the decision
    const auto off=f.run();
    require(off.reads.size()==2 && off.samples.empty() && off.reads[1].predicate &&
            !off.reads[1].predicate->expected && off.reads[1].predicate->word==0);
    f.users[18]++;
    rejects("stale_scalar_predicate",[&]{ rebind(off); });
    f.users[18]--;
    f.bad(p+42,0x80021210); // v16 is still pending on the skipped arm
    bits=0x3f800000;
    rejects("stale_scalar_predicate",[&]{ rebind(off); });
    f.memory.data=full.first(0x714);
    rejects("missing_range",[&]{ f.run(); });
    f.memory.data=full;
    c[p+42]=0x80021210; // the selected arm drained v16 before the join
    const auto on=f.run();
    c[p+42]=0x80021205;
    require(on.reads.size()==4 && on.reads[1].predicate && on.reads[1].predicate->expected &&
            on.reads[2].offset==0x710 && on.reads[2].bytes==8 &&
            on.reads[3].offset==0x720 && on.reads[3].bytes==16 && !on.samples.empty());
    f.users[18]++;
    rejects("stale_scalar_predicate",[&]{ rebind(on); });
    f.users[18]--;
    bits=0;
    rejects("stale_scalar_predicate",[&]{ rebind(on); });
    for (Word x : {0u,0x3f800000u}) {
        bits=x;
        f.bad(p-37,wait0|256);
        f.bad(p-29,0x86860015);
        f.bad(p-21,0x86268208);
        f.bad(p-2,0x7c020a80);
        f.bad(p-1,0xbf860028);
        f.bad(p,0xf4241a8e);
        f.bad(p+1,0xfa000714);
        f.bad(p+2,0xf428000c);
        f.bad(p+4,wait0|256);
        f.bad(p+31,0xbf8c3f71);
    }
}
}
int main() {
    restored_vote();
    exec_pair();
    vote(28,false);
    vote(24,false);
    vote(24,true);
}
