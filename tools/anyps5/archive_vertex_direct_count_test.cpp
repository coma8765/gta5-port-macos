#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;

void require(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("direct count mismatch at " + std::to_string(site.line()));
}
void rejects(std::string_view why, auto run) {
    try { run(); }
    catch (const Error& e) { require(why == e.reason); return; }
    throw std::runtime_error("accepted invalid snapshot");
}
void unsupported(auto run) {
    try { run(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("accepted unverified count arm");
}

// This optional observer must leave other SCC users alone. In particular
// a pending reload and a copied offset expression are not live counts.
void capture_controls() {
    const Word code[]{0xbf088029,0xbf810000};
    auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
    auto cmp = program.instructions.front();
    ScalarMemory sm(8);
    std::vector<Read> reads;
    std::string args;
    std::array<std::string,108> words{};
    const unsigned mandatory[]{0,1};
    VertexCountArm arm;
    auto capture = [&] {
        arm.capture(cmp,sm,reads,mandatory,words);
        return arm.compare != nullptr;
    };
    require(!capture());
    sm.load(reads,args,true,12,41,1,28);
    require(!capture());
    sm.wait();
    require(capture());
    const auto original = sm.value(41);
    sm.define(41,original);
    require(!capture());
    sm.load(reads,args,true,12,41,1,12);
    require(!capture());
    sm.wait();
    require(capture() && arm.load == 1);
    cmp.source0.reg = 40; // stale decoded register
    require(!capture());
    cmp = program.instructions.front();
    cmp.source1.value = 1;
    require(!capture());
}

void exercise(bool vcc) {
    constexpr Word wait = 0xbf8cc07f;
    // One variant overwrites the count on issue. The other uses VCC_LO
    // and writes low SGPRs. Both replace the matrix again after the join.
    const Word base = vcc ? 20 : 8, dst = vcc ? 0 : 36, reg = vcc ? 106 : 41;
    const Word wide = 0xf4300000u | dst << 6 | base >> 1;
    WordBuffer vertex{0x8000,{
        0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
        0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1,
        0xf4281000u | base >> 1,0xfa000030, // mandatory 64-byte prefix
        0xf4281100u | (base+4) >> 1,0xfa000020, // count slot extends beyond test word
        0xf4200000u | reg << 6 | (base+4) >> 1,0xfa00001c,wait,
        0x7e140305,0x7e160308,0x7e180305,0x7e1a0308,
        0xbf088000u | reg,0x10040b08,0xbf840000,wide,0xfa000050,wait}};
    auto& code = vertex.words;
    for (Word j = 0; j < 4; ++j) {
        const Word v = 10+j;
        code.insert(code.end(),{0xd5410000u | v,(dst+8+j) | (261u << 9) | ((dst+12+j) << 18)});
        if (vcc && j == 2)
            code.push_back(0x3e000000u | v << 17 | 8 << 9 | (dst+4+j));
        else
            code.insert(code.end(),{0xd5410000u | v,(dst+4+j) | (264u << 9) | ((256+v) << 18)});
        code.push_back(0x3e000000u | v << 17 | 5 << 9 | (dst+j));
    }
    code[27] |= code.size()-28;
    code.insert(code.end(),{wide,0xfa000000,wait,0xf80008cf,0x0d0c0b0a,0xbf810000});
    std::array<Word,20> users{};
    const auto root = base-8;
    std::array<Word,4> matrix{0x1000,16u<<16,9,0x4dfac}, control{0x2000,16u<<16,3,0x4dfac};
    std::ranges::copy(matrix,users.begin()+root);
    std::ranges::copy(control,users.begin()+root+4);
    std::array<Word,36> data{};
    std::array<Word,12> counts{};
    counts[0] = counts[6] = counts[8] = 1;
    auto& count = counts[7];
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(x.data()),sizeof(x));
    };
    Snapshot memory[]{{0x1000,bytes(data).first(64)},{0x2000,bytes(counts)},
                      {0x201c,bytes(counts).subspan(28,4)}};
    auto all = std::span(memory);
    VertexState draw{.base=vertex.address,.users=users,.memory=all.first(2),.vertex_count=3};
    auto translate = [&] {
        MetalStage result;
        draw.with_linked_pairs(vertex,[&](const MetalStage& stage,std::span<const Bound> buffers) {
            require(buffers.size() == 2);
            result = stage;
        });
        return result;
    };
    auto rebind = [&](const MetalStage& stage) {
        return archive_graphics::bind(stage.reads,users,draw.memory);
    };
    unsupported([&]{ vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw); });
    // A linked draw with a plain user comparison and no count arm
    // must acquire neither a predicate nor a resource requirement.
    auto other = vertex;
    other.words.resize(14);
    other.words.insert(other.words.end(),{0xbf088000u | base,0xf80008cf,0x08050805,0xbf810000});
    draw.with_linked_pairs(other,[](const MetalStage& stage,std::span<const Bound> buffers) {
        require(stage.reads.empty() && buffers.empty());
    });
    const auto skip = translate();
    require(skip.reads.size() == 4 && skip.reads[2].offset == 28 &&
            skip.reads[2].predicate && !skip.reads[2].predicate->expected &&
            skip.reads[2].predicate->op == ScalarCompare::direct_u32_gt_zero &&
            skip.source.contains("return float4(as_type<float>(r0), as_type<float>(r1)"));
    require(rebind(skip).front().data.size() == 64);
    // Only the requested word at +28 controls this stage. Then move
    // the load to +16 in the same slot and reverse the two decisions.
    counts[4] = 0x80000000u;
    require(rebind(skip).front().data.size() == 64);
    code[19] = 0xfa000010;
    rejects("missing_range",translate);
    counts[4] = 0;
    count = 1;
    const auto shifted = translate();
    require(shifted.reads[2].offset == 16 && shifted.reads.size() == 4);
    rejects("stale_scalar_predicate",[&]{ rebind(skip); });
    count = 0;
    require(rebind(shifted).front().data.size() == 64);
    counts[4] = 1;
    rejects("stale_scalar_predicate",[&]{ rebind(shifted); });
    code[19] = 0xfa00001c;
    auto malformed = skip;
    malformed.reads[2].parent = 0;
    rejects("invalid_scalar_predicate",[&]{ rebind(malformed); });
    malformed = skip;
    malformed.reads[2].predicate->word = 1;
    rejects("invalid_scalar_predicate",[&]{ rebind(malformed); });
    count = 0x80000000u;
    rejects("stale_scalar_predicate",[&]{ rebind(skip); });
    rejects("missing_range",translate);
    memory[0].data = bytes(data).first(143);
    rejects("missing_range",translate);
    memory[0].data = bytes(data);
    const auto active = translate();
    require(active.reads.size() == 5 && active.reads[2].predicate->expected &&
            active.reads[3].offset == 80 && active.reads[3].bytes == 64 &&
            active.reads[3].sgpr == root && active.reads.back().offset == 0);
    for (unsigned j = 20; j < 36; ++j)
        require(active.source.contains("b"+std::to_string(root)+"["+std::to_string(j)+"]"));
    require(active.source.contains("return float4(as_type<float>(r7), as_type<float>(r10)"));
    counts[0] = counts[6] = counts[8] = 0;
    count = 1;
    data[35] = 73;
    const auto changed = rebind(active);
    require(changed.front().data.size() == 144 && changed.front().data.data() == bytes(data).data());
    // Relocate the count to a different valid descriptor. Its new high
    // bit alone must choose the active arm, independently of the old slot.
    auto alternate = counts;
    alternate[7] = 0;
    auto saved = memory[2];
    memory[2] = {0x3000,bytes(alternate)};
    draw.memory = all;
    users[root+4] = 0x3000;
    rejects("stale_scalar_predicate",[&]{ rebind(active); });
    require(translate().reads.size() == 4);
    alternate[7] = 0x80000000u;
    require(translate().reads.size() == 5);
    users[root+4] = 0x2000;
    draw.memory = all.first(2);
    memory[2] = saved;
    users[root+2] = 4;
    rejects("buffer_bounds",translate);
    users[root+2] = 9;
    users[root+4] += 256;
    rejects("missing_range",translate);
    users[root+4] -= 256;
    count = 0;
    memory[0].data = bytes(data).first(64);
    rejects("stale_scalar_predicate",[&]{ rebind(active); });
    draw.memory = all;
    rejects("overlapping_snapshot",translate);
    draw.memory = all.first(2);
    // Logical requests are present, but the shared prefix is incomplete.
    memory[1] = {0x201c,bytes(counts).subspan(28)};
    rejects("missing_range",translate);
    memory[1] = {0x2000,bytes(counts)};
    draw.fixture = draw.memory;
    rejects("invalid_pair_draw",translate);
    draw.fixture = {};

    auto mutate = [&](unsigned index, Word value) {
        auto old = code[index];
        code[index] = value;
        unsupported(translate);
        code[index] = old;
    };
    for (Word value : {0u,1u}) {
        count = value;
        memory[0].data = bytes(data).first(count ? 144 : 64);
        mutate(20,wait | 0x100); // pending count
        mutate(25,0xbf088100u | reg);
        mutate(26,0xbf068080); // stale SCC
        mutate(27,code[27]-1); // alternate join
        mutate(28,0xf4300000u | base << 6 | base >> 1); // overwrites descriptor
        mutate(28,0xf4300000u | dst << 6 | (base+4) >> 1); // count descriptor
        mutate(30,wait | 0x100);
        mutate(30,0x7e140200u | dst); // early use
        require(translate().reads.size() == 4+value);
    }
}
}
int main() {
    capture_controls();
    exercise(false);
    exercise(true);
}
