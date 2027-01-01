#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<ps5::gpu::Word>;

static void check(bool value, std::source_location at = std::source_location::current()) {
    if (!value) throw std::runtime_error("late descriptor mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(pc))) return;
        throw;
    }
    throw std::runtime_error("unsafe late descriptor accepted");
}

int main() {
    constexpr unsigned lgkm = 0xbf8cc07f, vm = 0xbf8c3f70;
    const Code varying{
        0xf4080806,0xfa000020,lgkm,       // s32:35 from s12:13
        0x7e000280,0x7e020280,            // initialize both exports
        0xe0002000,0x80080200,vm,         // mandatory X view, v2
        0x7c0804f2,0xbe98246a,0xbf88000a, // compare, save s24:25, EXECZ
        0x4a060481,0xf4080106,0xfa000020, // v3 = v2+1, reload s4:7
        0x7d840481,0x7e080280,0x7e0a0280,lgkm,
        0xe0002000,0x80010003,vm,         // guarded X into v0
        0xbefe0418,0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(varying);
    check(stage.reads.size() == 2 && stage.reads[0].slot == stage.reads[1].slot);
    check(stage.buffers.size() == 1 && stage.buffers.front().descriptor.load == 0);
    check(stage.source.contains("word72_0 = (") && stage.source.contains("join84_0"));
    auto bad = varying;
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,unsigned>>{
        {13,0xfa000030}, {12,0xf4080107}, // different entry or pointer
        {14,0x7d840404}, {15,0x7e080204}, // pending scalar operands
        {17,lgkm | 0x100}, {19,0x80020003}, {18,0xe0002004},
        {21,0xbefe041a}, {6,0x80000200}}) {
        bad = varying;
        bad[index] = word;
        reject(bad,index == 21 ? 40 : 48);
    }
    bad = varying;
    bad[20] = 0x7e020300; // use v0 before VM drain
    reject(bad,80);
    bad = varying;
    bad.insert(bad.begin()+22,0x7e020204); // descriptor cannot escape the join
    reject(bad,88);
    bad = varying;
    bad.insert(bad.begin()+9,{0xf4000a06,0xfa000010}); // pending before the split
    reject(bad,56);
    bad = varying;
    bad.insert(bad.begin()+9,0xbe8d0380); // replace the reaching high word
    reject(bad,52);
    bad = varying;
    bad[20] = vm | 1; // unretired local issue at reconvergence
    reject(bad,88);
    auto skip = varying;
    skip[9] = 0xbe982480;
    const auto bypass = lower(skip);
    check(bypass.buffers.size() == 1 && bypass.reads.size() == 1);
    check(!bypass.source.contains("word72_0"));
    std::array<uint32_t,14> users{};
    users[12] = 0x1000;
    std::array<uint8_t,16> data{};
    ps5::gpu::Snapshot memory[]{{0x1020,data}};
    for (const auto* plan : {&stage,&bypass}) {
        const auto bound = archive_graphics::bind(plan->reads,users,memory);
        check(bound.size() == 1 && bound.front().data.data() == data.data() &&
              bound.front().data.size() == data.size());
    }
    auto missing = [&] {
        try { archive_graphics::bind(stage.reads,users,memory); }
        catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted incomplete descriptor");
    };
    memory[0].data = std::span(data).first(15);
    missing();
    memory[0].data = data;
    users[12] += 16;
    missing();
}
