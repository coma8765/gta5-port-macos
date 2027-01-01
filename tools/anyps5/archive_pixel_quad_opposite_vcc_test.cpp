#include <bit>
#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("opposite VCC mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& words, const PixelRequest& request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request);
}

static void reject(const Code& words, std::string_view reason, const PixelRequest& request = {}) {
    try { lower(words,request); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe VCC path");
}

// A direct quad supplies the same scalar to both comparisons. Keep the
// predicates separate because the AND replaces both halves of VCC.
static Code program(bool guarded, bool payload) {
    Code code{
        0xf4280a0c,0xfa000000,0xbf8cc07f, // s40:43 from s24
        0x7c1a50f9,0x86860080,           // VCC = 0 != s40
        0x7c1a50f9,0x86868af2};          // s10:11 = 1 != s40
    if (guarded) code.insert(code.end(),{
        0xbf860000,0x7e0002f2,           // zero goes to the alternate
        0x87ea0a7e,0xbf870000});         // VCC = EXEC & s10:11
    if (payload) code.insert(code.end(),{
        0xf428080e,0xfa000410,0xf428090e,0xfa000430,0xbf8cc07f,
        0x7e000220,0x06000027});         // v0 = s32 + s39
    else code.push_back(0x7e0002f4);
    if (guarded) {
        code[10] += code.size()-11;
        code[7] += code.size()+1-8;
        code.insert(code.end(),{0xbf820001,0x7e000280});
    }
    code.insert(code.end(),{0xf800180f,0,0xbf810000});
    return code;
}

static void votes(const Code& code) {
    using namespace ShaderRecompiler;
    const auto decoded = RdnaInstructionDecoder{}.Decode(code);
    const auto* first = FindInstructionAtProgramCounter(decoded,12);
    const auto* other = FindInstructionAtProgramCounter(decoded,20);
    check(first && other && first->op == RdnaOpcode::VCmpNeqF32 && other->op == first->op &&
          first->source1.reg == 40 && other->source1.reg == 40 &&
          first->source0.value == 0 && other->source0.value == 0x3f800000 &&
          first->destination.kind == RdnaOperandKind::VccLo && other->destination.reg == 10);
    const auto* zero = FindInstructionAtProgramCounter(decoded,28);
    const auto* mask = FindInstructionAtProgramCounter(decoded,36);
    const auto* nonzero = FindInstructionAtProgramCounter(decoded,40);
    check(zero && zero->op == RdnaOpcode::SCbranchVccz && zero->branchTarget == 76);
    check(mask && mask->op == RdnaOpcode::SAndB64 && mask->source0.kind == RdnaOperandKind::ExecLo &&
          mask->source1.reg == other->destination.reg && mask->destination.kind == RdnaOperandKind::VccLo);
    check(nonzero && nonzero->op == RdnaOpcode::SCbranchVccnz && nonzero->branchTarget == 72);
    // Model empty, lower-only, upper-only and mixed active sets. Compare
    // the wave decisions with an independent binary32 classification.
    for (uint64_t exec : {0ull,1ull,0x80000000ull,1ull<<32,1ull<<63,(1ull<<60)|3ull}) {
        for (Word bits : {0u,0x80000000u,1u,0x3f7fffffu,0x3f800000u,0x3f800001u,
                          0xbf800000u,0x7f800000u,0x7fc00001u}) {
            const auto x = std::bit_cast<float>(bits);
            const auto vcc = x != std::bit_cast<float>(Word(first->source0.value)) ? exec : 0;
            const auto saved = x != std::bit_cast<float>(Word(other->source0.value)) ? exec : 0;
            const bool alternate = !vcc;
            const bool read = !alternate && !(saved & exec);
            check(alternate == (!exec || !(bits & 0x7fffffffu)));
            check(read == (exec && bits == 0x3f800000u));
        }
    }
}

int main() {
    const auto conditional = program(true,true);
    votes(conditional);
    reject(conditional,"unproven pixel scalar read path at byte 44");
    const auto symbolic = lower(program(true,false));
    check(symbolic.reads.size() == 1 && symbolic.source.contains("rdna_compare(0u, b24[0], 13u)") &&
          symbolic.source.contains("rdna_compare(1065353216u, b24[0], 13u)"));
    auto always = program(false,true);
    const auto live = lower(always);
    check(live.reads.size() == 3 && live.reads[1].sgpr == 28 && live.reads[2].sgpr == 28 &&
          live.reads[1].slot == live.reads[2].slot && live.reads[1].offset == 0x410 &&
          live.reads[2].offset == 0x430 && live.reads[1].bytes == 16 && live.reads[2].bytes == 16);
    auto bad = always;
    bad[2] |= 0x100;
    reject(bad,"at byte 12");
    bad = always;
    bad[11] |= 0x100;
    reject(bad,"at byte 48");

    PixelRequest request;
    request.users.resize(32);
    const Word descriptors[]{0x1000,16u<<16,2,0x4dfac,0x2000,16u<<16,68,0x4dfac};
    std::ranges::copy(descriptors,request.users.begin()+24);
    std::array<Word,4> control{};
    std::array<uint8_t,0x440> payload{};
    Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(control.data()),sizeof(control)}},
                      {0x2000,payload}};
    request.memory = memory;
    for (Word bits : {0u,0x3f800000u,0x40000000u}) {
        control[0] = bits;
        reject(conditional,"unproven pixel scalar read path at byte 44",request);
    }
    const auto prior = archive_graphics::bind(symbolic.reads,std::span(request.users).first(28),
                                               std::span(memory).first(1));
    check(prior.size() == 1 && prior.front().data.size() == 16);
    const auto bound = archive_graphics::bind(live.reads,request.users,memory);
    check(bound.size() == 2 && bound.back().data.size() == payload.size());
    memory[1].data = std::span(payload).first(payload.size()-1);
    try {
        archive_graphics::bind(live.reads,request.users,memory);
        throw std::runtime_error("accepted truncated second quad");
    } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
}
