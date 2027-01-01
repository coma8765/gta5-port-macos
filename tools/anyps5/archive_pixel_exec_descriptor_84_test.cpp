#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("shared sampler mismatch at line "+std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte "+std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unproven sampler");
}

int main() {
    constexpr Word lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    const Code code{
        0xbefc031e,0xbe9e047e,0xbefe0a7e,
        0xc8100000,0xc8140100,0xc8110001,0xc8150101,
        0x7c020880,0xbe98246a,0xbf880007,0x7e060280,
        0xf408000e,0xfa000010,lgkm,0xf09c0108,0x40004,vm,
        0x8afe7e18,0xbf880005,
        0xf408000e,0xfa000010,lgkm,0xf09c0108,0x40004,
        0xbefe0418,vm,0xbefe041e,0xf800180f,0,0xbf810000};
    auto stage = lower(code);
    check(stage.reads.size()==2 && stage.samples.size()==2);
    check(stage.source.contains("texel56 = (p28) ? image0.sample") &&
          stage.source.contains("texel88 = (!p28) ? image1.sample") &&
          stage.source.contains("join96_0 = !p28 ? as_type<uint>(texel88.x) : as_type<uint>(texel56.x)"));
    for (unsigned n : {0u,1u}) {
        const auto& r = stage.reads[n];
        check(r.raw && r.sgpr==28 && r.offset==16 && r.bytes==16 && r.slot==28 && r.parent==-1);
        check(stage.samples[n] == Sample{{-1,16},{int(n),0}});
    }
    // Save to VCC itself. The flip must read the original EXEC there,
    // even though the predicate used the previous VCC definition.
    auto vcc = code;
    vcc[8]=0xbeea246a;
    vcc[17]=0x8afe7e6a;
    vcc[24]=0xbefe046a;
    check(lower(vcc).source==stage.source);

    // Force each edge separately. Make the skipped arm point at a
    // different descriptor. Only the live sampler may appear at bind.
    for (bool first : {false,true}) {
        auto fixed=code;
        fixed[8]=first ? 0xbe98247e : 0xbe982480;
        fixed[first ? 20 : 12]=0xfa000020;
        ++fixed[18];
        fixed.insert(fixed.begin()+24,vm);
        const auto live=lower(fixed);
        check(live.reads.size()==1 && live.reads.front().offset==16 &&
              live.samples.size()==1 && live.source.contains(first ? "texel56" : "texel88"));
    }
    std::array<Word,30> users{};
    const Word image[]{0x80,0x43800000,0x80004000,0x90000fac,63,0,0,0};
    std::ranges::copy(image,users.begin()+16);
    users[28]=0x1000;
    std::array<Word,4> sampler{0x92};
    std::array<uint8_t,512> pixels{};
    pixels[0]=37;
    Snapshot memory[]{{0x1010,{reinterpret_cast<const uint8_t*>(sampler.data()),16}},
                      {0x8000,pixels}};
    auto resolve = [&] {
        const auto bound=archive_graphics::bind(stage.reads,users,memory);
        check(bound.size()==1 && bound[0].data.size()==16);
        for (const auto& sample : stage.samples)
            check(resolve_sample(sample,stage.reads,bound,users,memory).image.bytes[0]==37);
    };
    resolve();
    auto stale = [&](std::string_view reason) {
        try { resolve(); }
        catch (const Error& e) { check(reason==e.reason); return; }
        throw std::runtime_error("accepted stale sampler");
    };
    users[28]=0x2000;
    stale("missing_range");
    memory[0].address=0x2010;
    resolve();
    sampler[3]=1;
    stale("unsupported_sampler");
    sampler[3]=0;
    memory[0].data=memory[0].data.first(15);
    stale("missing_range");

    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {13,lgkm | 0x100}, {21,lgkm | 0x100}, // each arm must retire
        {19,0xf408000c}, {20,0xfa000020},      // different pointer or offset
        {18,0xbf880004}, {24,0xbefe041a},     // wrong target or restore
        {23,0x20004}, {23,0x240004},          // different image or sampler
        {25,vm | 1u}}) {
        auto bad=code;
        bad[index]=value;
        reject(bad,44);
    }
    auto bad=code;
    bad.insert(bad.begin()+16,{0xf408010e,0xfa000000,lgkm});
    bad[9]+=3;
    reject(bad,64); // only the first arm needs this additional descriptor
    bad=code;
    bad.insert(bad.begin()+13,{0xf408010e,0xfa000020});
    bad[9]+=2;
    reject(bad,44); // shared drain with a first-arm-only descriptor
    bad=code;
    bad[22]=0xf0800108;
    reject(bad,88); // common binding does not prove implicit derivatives
    bad=code;
    bad.insert(bad.begin()+16,{0xf4240a00,0xfa000010,lgkm});
    bad[9]+=3;
    reject(bad,44); // conditional child
    bad=code;
    bad.insert(bad.begin()+16,{0xf09c0108,0x20204});
    bad[9]+=2;
    reject(bad,64); // additional image
    bad=code;
    bad.insert(bad.begin()+16,0xbe9d0380);
    ++bad[9];
    reject(bad,44); // modified pointer
    bad=code;
    bad[16]=vm | 1u;
    reject(bad,68); // first sample still outstanding at the flip
    bad=code;
    bad.insert(bad.begin()+26,0x7e040200);
    reject(bad,104); // local scalar definitions cannot escape
}
