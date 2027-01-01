#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using ps5::gpu::Word;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("SCC word mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (message.contains("at byte " + std::to_string(pc)) && message.contains(reason)) return;
        throw;
    }
    throw std::runtime_error("unexpected SCC word acceptance");
}

enum class Consumer { add, mad, mac };
struct Shape {
    unsigned base, offset;
    Consumer op;
    bool quad;
};

constexpr Word lgkm = 0xbf8cc07f;
static unsigned payload(Code& code, Shape shape) {
    // MAD reads two separately issued words from different descriptors.
    const bool high = shape.op == Consumer::mad;
    code.insert(code.end(),{(high ? 0xf4201ac0u : 0xf4201a80u) | (shape.base/2),
                            0xfa000000u | shape.offset});
    if (high) code.insert(code.end(),{0xf4201a80u | (shape.quad ? 6u : 0u),0xfa000000});
    const unsigned drain = code.size();
    code.push_back(lgkm);
    switch (shape.op) {
    case Consumer::add: code.push_back(0x0602006a); break; // v1 = lo + v0
    case Consumer::mad: code.insert(code.end(),{0xd5410001,0x01aa006b}); break; // hi*v0 + lo
    case Consumer::mac: code.insert(code.end(),{0xd51f8001,0x0002006a}); break; // v1 += lo*v0
    }
    return drain;
}

static void direct(Shape shape) {
    Code code{0x7e000280,0x7e020280};
    const auto drain = payload(code,shape);
    code.insert(code.end(),{0xf800180f,0x01000100,0xbf810000});
    const auto stage = lower(code);
    const bool high = shape.op == Consumer::mad;
    check(stage.reads.size() == (high ? 2u : 1u));
    const auto& word = stage.reads.front();
    check(word.prefix() && word.sgpr == shape.base && word.offset == shape.offset && word.bytes == 4);
    std::array<Word,24> users{};
    std::array<uint8_t,624> first{};
    std::array<uint8_t,4> second{};
    ps5::gpu::Snapshot memory[]{{0x1000,std::span(first).first(shape.offset+4)},{0x2000,second}};
    for (const auto& r : stage.reads) {
        const auto base = r.sgpr;
        users[base] = base == shape.base ? 0x1000 : 0x2000;
        users[base+1] = 16u << 16;
        users[base+2] = r.offset/16 + 1;
        users[base+3] = 0x4dfac;
    }
    if (high) {
        const auto& sibling = stage.reads.back();
        check(sibling.prefix() && sibling.sgpr == (shape.quad ? 12u : 0u) &&
              !sibling.offset && sibling.bytes == 4 && sibling.slot != word.slot);
    }
    const auto bound = archive_graphics::bind(stage.reads,users,memory);
    check(bound.size() == stage.reads.size());
    const auto view = std::ranges::find(bound,word.slot,&Bound::slot);
    check(view != bound.end() && view->data.size() == shape.offset+4);
    for (unsigned n = 0; n < stage.reads.size(); ++n) {
        auto full = memory[n].data;
        memory[n].data = full.first(full.size()-1);
        try { archive_graphics::bind(stage.reads,users,memory); check(false); }
        catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        memory[n].data = full;
    }
    code[drain] |= 0x100;
    reject(code,4*(drain+1),"scalar dataflow");
}

static void guarded(Shape shape, bool discard) {
    Code code{0x7e000280,0x7e020280};
    if (shape.quad) {
        // Keep the original mask separate from WQM helpers. The comparison
        // is varying unless VCC is replaced by EXEC before ANDN2.
        code.insert(code.end(),{0xbe98047e,0xbefe0a7e,
                                0xf09c0108,0x00400200,0xbf8c3f70, // v2 from mandatory sample
                                0x7c080480});
        if (discard) code.push_back(0x85ea807e);
        code.push_back(0x8a986a18);
    } else {
        // Both compare operands are scalar, but the threshold result is
        // unknown without the draw. Only the predicate buffer is mandatory.
        code.insert(code.end(),{0xbeea03ff,0x3f000000,0xf4200806,0xfa00000c,lgkm,
                                0x7c02d4f9,0x86860020,0x8aea6a7e});
    }
    const unsigned branch = code.size();
    code.insert(code.end(),{0xbf840000,shape.quad ? 0xbefe0a18u : 0xbefe046au});
    const unsigned pc = 4*code.size();
    payload(code,shape);
    if (shape.quad) code.push_back(0xbefe0418);
    code.insert(code.end(),{0xf800180f,0x01000100,0xbf810000});
    code[branch] |= code.size()-branch-1;
    code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    if (!discard) {
        reject(code,pc,"unproven pixel scalar read path");
        if (shape.quad) {
            code[6] |= 1; // the VM result must arrive before the mask comparison
            reject(code,28,"unsupported pixel operation");
        } else {
            code[6] |= 0x100; // the predicate word must arrive before the mask comparison
            reject(code,28,"scalar dataflow");
        }
        return;
    }
    const auto skipped = lower(code);
    check(skipped.samples.size() == 1 && skipped.reads.empty() &&
          skipped.source.contains("discard_fragment"));
    check(archive_graphics::bind(skipped.reads,{},{}).empty());
}

int main() {
    for (Shape shape : {Shape{0,0,Consumer::add,false}, Shape{4,356,Consumer::mad,false},
                        Shape{12,620,Consumer::mac,true}, Shape{12,0,Consumer::add,true},
                        Shape{20,356,Consumer::mad,true}}) {
        direct(shape);
        guarded(shape,false);
        if (shape.quad) guarded(shape,true);
    }
}
