#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;

void require(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("count arm mismatch at " + std::to_string(site.line()));
}
void rejects(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& e) { require(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid binding");
}
void unsupported(auto run) {
    try { run(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("accepted unproven arm");
}

void exercise(bool pair) {
    constexpr Word wait = 0xbf8cc07f;
    // Both table entries are mandatory. The count is a single child of
    // the first entry. Only the active wave needs the second entry's data.
    const Word reg = pair ? 106 : 40;
    WordBuffer vertex{0x8000,{
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        0xf4080c10,0xfa000010,0xf4080d10,0xfa000040,wait,
        0xf4200018u | reg << 6,0xfa00001c,wait,0xbf088000u | reg,
        0x7c080a80, // overwrite VCC after SCC was established
        0xbf840000,0xf4080410,0xfa000040,wait}};
    auto& code = vertex.words;
    if (pair) code.insert(code.end(),{0xf4280508,0xfa000090});
    code.insert(code.end(),{0xf4300008,0xfa000020,wait,
        0x060a0a00,0x0610100f}); // v5 += s0, v8 += s15
    if (pair) code.push_back(0x060a0a16); // v5 += s22
    code[24] |= code.size()-25;
    code.insert(code.end(),{0xf80008cf,0x08050805,0xbf810000});

    std::array<Word,26> users{};
    users[24] = 0x1000;
    std::array<Word,4> control{0x2000,16u<<16,2,0x4dfac};
    std::array<Word,4> payload{0x3000,16u<<16,10,0x4dfac};
    Word count = 0;
    std::array<Word,16> matrix{};
    std::array<Word,4> quad{};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(&x),sizeof(x));
    };
    Snapshot memory[]{{0x1010,bytes(control)},{0x1040,bytes(payload)},{0x201c,bytes(count)},
                      {0x3020,bytes(matrix)},{0x3090,bytes(quad)},{0x201c,bytes(count)}};
    auto all = std::span(memory);
    VertexState draw{.base=vertex.address,.users=users,.memory=all.first(3),.vertex_count=3};
    auto translate = [&] {
        MetalStage result;
        draw.with_linked_pairs(vertex,[&](const MetalStage& stage,std::span<const Bound>) {
            result = stage;
        });
        return result;
    };
    auto rebind = [&](const MetalStage& stage) {
        return archive_graphics::bind(stage.reads,users,draw.memory);
    };
    const auto skip = translate();
    require(skip.reads.size() == 3 && skip.reads[2].predicate &&
            skip.reads[2].predicate->op == ScalarCompare::u32_gt_zero &&
            !skip.reads[2].predicate->expected && skip.source.contains("return float4(as_type<float>(id), as_type<float>(inst)"));
    auto unlinked = [&] {
        vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw);
    };
    unsupported(unlinked);
    count = 0x80000000u; // unsigned nonzero, floating negative zero
    rejects("stale_scalar_predicate",[&]{ rebind(skip); });
    rejects("missing_range",translate);
    if (pair) {
        draw.memory = all.first(4);
        rejects("missing_range",translate);
    }
    draw.memory = all.first(4+pair);
    const auto active = translate();
    require(active.reads.size() == 5+pair && active.reads[2].predicate->expected);
    require(active.source.contains(pair
        ? "return float4(as_type<float>(r2), as_type<float>(r1)"
        : "return float4(as_type<float>(r0), as_type<float>(r1)"));
    const auto& wide = active.reads.back();
    require(wide.parent == 3 && wide.offset == 32 && wide.bytes == 64);
    auto use = [&](const Read& read, unsigned j) {
        return active.source.contains("b"+std::to_string(read.slot)+"["+std::to_string(j)+"]");
    };
    require(use(wide,0) && use(wide,15));
    if (pair) require(active.reads[4].parent == 3 && active.reads[4].bytes == 16 &&
                      active.reads[4].offset == 144 && use(active.reads[4],2));
    for (Word x : {1u,0xffffffffu}) {
        count = x;
        matrix[15] = x;
        auto buffers = rebind(active);
        auto b = std::ranges::find(buffers,wide.slot,&Bound::slot);
        require(b != buffers.end() && b->data.data() == bytes(matrix).data() && b->data.size() == 64);
    }
    auto malformed = active;
    malformed.reads[2].predicate->word = 1;
    rejects("invalid_scalar_predicate",[&]{ rebind(malformed); });
    malformed = active;
    malformed.reads[2].parent = -1;
    rejects("invalid_scalar_predicate",[&]{ rebind(malformed); });
    auto overlap = memory[5];
    memory[5] = memory[3];
    draw.memory = all;
    rejects("overlapping_snapshot",translate);
    memory[5] = overlap;
    draw.memory = all.first(4+pair);
    if (pair) {
        memory[4].data = bytes(quad).first(15);
        rejects("missing_range",translate);
        memory[4].data = bytes(quad);
    }
    memory[3].data = bytes(matrix).first(63);
    rejects("missing_range",translate);
    memory[3].data = bytes(matrix);
    payload[0] += 16;
    rejects("missing_range",translate);
    payload[0] -= 16;
    draw.memory = all.first(3);
    count = 0;
    rejects("stale_scalar_predicate",[&]{ rebind(active); });
    draw.memory = all;
    rejects("overlapping_snapshot",translate);
    draw.memory = all.first(2);
    rejects("missing_range",translate);
    draw.memory = all.first(3);
    users[24] += 0x100;
    rejects("missing_range",translate);
    users[24] -= 0x100;
    auto mutate = [&](unsigned index, Word value) {
        const Word old = code[index];
        code[index] = value;
        unsupported(translate);
        code[index] = old;
    };
    // A fresh scalar definition before the comparison is not the load.
    if (!pair) {
        code.insert(code.begin()+22,0xbea80380); // s40 = 0
        unsupported(translate);
        code.erase(code.begin()+22);
    }
    mutate(21,wait | 0x100); // count pending
    mutate(22,0xbf088100u | reg); // > 1
    mutate(23,0xbf068080); // intervening SCC writer
    mutate(24,0xbf840002); // exit into the descriptor drain
    mutate(26,0xfa000050); // different table entry
    mutate(27,wait | 0x100);
    mutate(pair ? 32 : 30,wait | 0x100);
    require(translate().reads.size() == 3);
    draw.memory = all.first(4+pair);
    count = 1;
    mutate(27,wait | 0x100);
    mutate(pair ? 32 : 30,wait | 0x100);
    require(translate().reads.size() == active.reads.size());
}
}
int main() {
    exercise(false);
    exercise(true);
}
