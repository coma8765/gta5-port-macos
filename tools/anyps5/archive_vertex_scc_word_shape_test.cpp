// Generated CPU draw controls. Build with archive_vertex_test's include flags.
#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
constexpr Word wait = 0xbf8cc07f;

void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("nested count mismatch at " + std::to_string(site.line()));
}
void rejects(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("accepted invalid draw");
}
void unsupported(auto run) {
    try { run(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("accepted unproved count");
}

void exercise(bool gt) {
    WordBuffer vertex{0x8000,{
        0x871cff03,255,0x939dff03,0x80008,0x8f1e8c1d,0x887c1c1e,0xbf900009,
        0x819e1dc0,0x90fe1ec1,0xf8000941,0,0xbf8cff0f,0x819e1cc0,0x90fe1ec1,
        0xf4200604,0xfa0001ac,wait,0xbf088018, // s24 = b0[107], SCC = s24 > 0
        0x7e0c0305,0xbf840000,0x7e0c0308,     // v6 = id on skip, inst otherwise
        0xf4201a86,0xfa000000u + (gt ? 24u : 0u),0x7e0e0305,wait,
        gt ? 0xbf08806au : 0xbf076a80u,0xbf840000}};
    auto& code = vertex.words;
    // The x4 is conditional on the inner count in the GT form only.
    if (gt) code.insert(code.end(),{0xf4280e08,0xfa000050,wait});
    const auto formatted = code.size();
    code.insert(code.end(),{0xe00c2000,0x80050c05,0xbf8c3f70,0x100c1905});
    code[26] |= code.size()-27;
    if (!gt) code.insert(code.end(),{0x3e0c1105,0xf4280e08,0xfa000050});
    code.insert(code.end(),{0xf4300a08,0xfa000000,wait});
    for (Word j = 0; j < 4; ++j) {
        const Word v = 16+j;
        code.insert(code.end(),{0xd5410000u | v,(48+j) | (262u << 9) | ((52+j) << 18),
                                0x3e000000u | v << 17 | 8 << 9 | (44+j),
                                0x3e000000u | v << 17 | 5 << 9 | (40+j)});
    }
    code[19] |= code.size()-20;
    code.insert(code.end(),{0xf80008cf,0x06060606,0xbf810000});

    std::array<Word,16> users{0x1000,16u<<16,27,0x4dfac,0x2000,16u<<16,2,0x4dfac,
                              0x3000,16u<<16,6,0x4dfac,0x4000,16u<<16,3,0x4dfac};
    std::array<Word,108> outer{};
    std::array<Word,7> inner{};
    std::array<Word,24> payload{};
    std::array<Word,12> vertices{};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(x.data()),sizeof(x));
    };
    Snapshot memory[]{{0x1000,bytes(outer)},{0x2000,bytes(inner)},{0x3000,bytes(payload)},
                      {0x4000,bytes(vertices)},{0x2000,bytes(inner)}};
    auto all = std::span(memory);
    VertexState draw{.base=vertex.address,.users=users,.memory=all.first(1),.vertex_count=3};
    auto translate = [&] {
        MetalStage result;
        draw.with_linked_pairs(vertex,[&](const MetalStage& stage,std::span<const Bound> buffers) {
            for (const auto& r : stage.buffers) {
                const auto view = descriptor<4>(r.descriptor,stage.reads,buffers,users);
                (void)indexed_view(r,view,draw.memory,stage.reads,buffers,users,3);
            }
            result = stage;
        });
        return result;
    };
    auto rebind = [&](const MetalStage& stage) {
        return archive_graphics::bind(stage.reads,users,draw.memory);
    };
    unsupported([&]{ vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw); });
    auto& a = outer[107];
    auto& b = inner[gt ? 6 : 0];
    outer[0] = 1;
    inner[gt ? 0 : 6] = 1;
    const auto off = translate();
    check(off.reads.size() == 1 && off.buffers.empty() && off.reads[0].predicate &&
          !off.reads[0].predicate->expected && off.source.contains("return float4(as_type<float>(r0)"));
    // Neither skipped descriptor needs to exist in the user bank.
    draw.users = std::span(users).first(4);
    check(translate().reads.size() == 1);
    draw.users = users;
    a = 0x80000000u;
    rejects("stale_scalar_predicate",[&]{ rebind(off); });
    rejects("missing_range",translate);
    draw.memory = all.first(2);
    rejects("missing_range",translate); // tail still required on inner skip
    draw.memory = all.first(3);
    if (gt) memory[2].data = bytes(payload).first(64);
    const auto middle = translate();
    check(middle.reads.size() == (gt ? 3 : 4) && middle.buffers.empty() &&
          middle.reads[0].predicate->expected && middle.reads[1].predicate &&
          !middle.reads[1].predicate->expected && middle.reads[1].offset == (gt ? 24 : 0) &&
          middle.reads.back().bytes == 64);
    draw.users = std::span(users).first(12); // no formatted view on inner skip
    check(translate().buffers.empty());
    draw.users = users;
    b = 0x80000000u;
    rejects("stale_scalar_predicate",[&]{ rebind(middle); });
    if (gt) rejects("missing_range",translate);
    memory[2].data = bytes(payload);
    rejects("missing_range",translate); // selected formatted data
    draw.memory = all.first(4);
    const auto both = translate();
    check(both.reads.size() == 4 && both.buffers.size() == 1 &&
          both.reads[0].predicate->expected && both.reads[1].predicate->expected &&
          both.source != middle.source && middle.source != off.source);
    a = b = 1;
    check(rebind(both).size() == 3);
    auto wrong = both;
    wrong.reads[1].parent = 0;
    rejects("invalid_scalar_predicate",[&]{ rebind(wrong); });
    // A fresh inner decision may not reuse the retired outer slot.
    if (gt) {
        inner[0] = 0;
        check(rebind(both).size() == 3);
    }
    b = 0;
    rejects("stale_scalar_predicate",[&]{ rebind(both); });
    a = 0;
    draw.memory = all.first(1);
    rejects("stale_scalar_predicate",[&]{ rebind(middle); });
    rejects("stale_scalar_predicate",[&]{ rebind(both); });
    a = b = 1;
    draw.memory = all;
    rejects("overlapping_snapshot",translate);
    draw.memory = all.first(4);
    users[4] += 256;
    rejects("missing_range",translate);
    users[4] -= 256;
    memory[1].data = bytes(inner).first(gt ? 27 : 3);
    rejects("missing_range",translate);
    memory[1].data = bytes(inner);
    draw.fixture = draw.memory;
    rejects("invalid_pair_draw",translate);
    draw.fixture = {};
    auto mutate = [&](size_t n, Word value) {
        Word old = code[n];
        code[n] = value;
        unsupported(translate);
        code[n] = old;
    };
    for (Word value : {0u,1u}) {
        a = b = value;
        code.insert(code.begin()+17,0xbe980380); // replace s24 before SCMP
        unsupported(translate);
        code.erase(code.begin()+17);
        mutate(15,0xfa0001a8);
        mutate(16,wait | 256);
        mutate(17,0xbf088118);
        mutate(18,0xbf068018); // replaces SCC
        mutate(19,code[19]-1);
        mutate(21,0xf4201a84); // alias outer count descriptor
        mutate(21,0xf4201a8e); // s28:31 clobbered during setup
        mutate(22,0xfa000004);
        mutate(23,0x7e0e026a); // early VCC use
        mutate(24,wait | 256);
        code.insert(code.begin()+25,0xbeea0380); // replace retired VCC_LO
        ++code[19];
        unsupported(translate);
        --code[19];
        code.erase(code.begin()+25);
        mutate(25,0xbf076b80); // wrong VCC half
        mutate(26,code[26]+1);
        mutate(formatted+2,0xbf8c3f71);
        check(translate().buffers.size() == value);
    }
}
}

int main() {
    exercise(false);
    exercise(true);
}
