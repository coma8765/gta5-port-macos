// Standalone CPU control. Link frontend as for archive_bindings_test.
#include "archive_vertex.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) throw std::runtime_error("joined pair check at line " + std::to_string(where.line()));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // The direct read requires the prefix through the second pair word.
    // Its descriptor SGPRs are reused in the alternate. The table entry
    // itself is mandatory only after both arms have rejoined.
    WordBuffer vertex{0x8000,{
        0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
        0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1,
        0xf4200d0c,0xfa000de4,wait,
        0xf4080a04,0xfa000000,wait,0xf4200b14,0xfa000010,wait,
        0x7c1a58f9,0x8686b080,0xbeea0430,0xbf86001e}};
    auto& code = vertex.words;
    auto arm = [&](Word d, Word displacement, Word use) {
        const auto base = d/2;
        code.insert(code.end(),{
            0x7e0c02f2,0xf4080004u | d<<6,0xfa000020,0xf4080004u | (d+4)<<6,0xfa000030,wait,
            0xf4280000u | (d+8)<<6 | base,0xfa000000,0xf4241a80u | base,0xfa000040,
            0xf42c0000u | base,0xfa000000u | displacement,wait,
            0x7e0a0f06,0xe0002000,0x80000505u | ((d+4)/4)<<16,0xbf8c3f70,
            0x7c1d00f9,0x86060005,0xbe96246a,0xbf880007,
            0xf4080f12,0xfa000070,wait,0xf4241a9e,0xfa000de0,wait,use,0xbefe0416});
    };
    arm(12,160,0x7e0a026a);
    code.push_back(0xbf82001d);
    arm(24,96,0x7e0a026b);
    code.insert(code.end(),{0xf4080c12,0xfa000070,wait,0xf80008cf,0x08050805,0xbf810000});

    std::array<Word,30> users{};
    users[0] = 0x1000;
    users[28] = 0x5000;
    std::array<Word,4> desc{0x6000,16u<<16,224,0x4dfac};
    std::ranges::copy(desc,users.begin()+16);
    const std::array<Word,4> control{0x2000,16u<<16,2,0x4dfac}, table{0x3000,16u<<16,12,0x4dfac};
    const std::array<Word,4> indexed{0x4000,4u<<16,2,0x14204};
    Word gate = 0;
    std::array<uint8_t,32> selected{};
    std::array<Word,890> data{}, moved{};
    data[888] = 37;
    data[889] = 53;
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(&a),sizeof(a));
    };
    Snapshot memory[]{{0x1000,bytes(control)},{0x2010,bytes(gate)},{0x1020,bytes(table)},
        {0x1030,bytes(indexed)},{0x3000,bytes(table)},{0x3040,bytes(table).first(8)},
        {0x3060,selected},{0x5070,bytes(desc)},{0x6000,bytes(data)}};
    VertexState draw{.base=vertex.address,.users=users,.memory=memory,.vertex_count=3};
    unsigned slot = 16, calls = 0;
    auto run = [&] {
        draw.with_linked_pairs(vertex,[&](const MetalStage& stage, std::span<const Bound> buffers) {
            ++calls;
            require(stage.reads.size() == 14 && stage.reads.front().prefix() &&
                    stage.reads.front().slot == slot && stage.reads.back().raw);
            const auto b = std::ranges::find(buffers,slot,&Bound::slot);
            require(b != buffers.end() && b->data.data() == memory[8].data.data() &&
                    b->data.size() == sizeof(data));
            const auto& src = stage.source;
            const auto decl = "const device uint* joined_pair = b" + std::to_string(slot) + ";";
            require(src.contains(decl) && src.find(decl) < src.find("joined_pair["));
            for (bool right : {false,true}) {
                const std::string outer = right ? "(!(rdna_compare(0u, b1[0], 13u)))" :
                                                  "(rdna_compare(0u, b1[0], 13u))";
                const auto guard = outer + " && (rdna_compare(word" + (right ? "284" : "164") +
                                   "_0, 0u, 14u)) ? joined_pair";
                for (unsigned word : {888u,889u})
                    require(src.contains(guard + "[" + std::to_string(word) + "] : 0u"));
            }
        });
    };
    auto reject = [&](std::string_view why) {
        const auto before = calls;
        try { run(); }
        catch (const Error& e) { require(before == calls && e.reason == why); return; }
        catch (const std::runtime_error& e) {
            if (calls == before && std::string_view(e.what()).contains(why)) return;
            throw;
        }
        throw std::runtime_error("accepted invalid joined pair");
    };
    // Identical snapshots passed to the reusable translator confer no
    // synchronous lifetime or authority to specialize the binding.
    try {
        (void)vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw);
        require(false);
    } catch (const std::runtime_error& e) {
        require(std::string_view(e.what()).contains("unconditional x2 coverage"));
    }
    run();
    gate = 0x3f800000;
    memory[6].address = 0x30a0;
    run();
    const auto original = code;
    code[14] = 0xf4080d12; // another raw table read, no direct prefix
    code[15] = 0xfa000080;
    reject("missing_pair_binding");
    code = original;
    // Both paths still reload the same descriptor, but a matching
    // optional suffix cannot replace its mandatory read at the join.
    code.insert(code.begin()+86,{0xbf08806a,0xbf840003});
    reject("unconditional x4 coverage");
    code = original;
    memory[7].data = bytes(desc).first(15);
    reject("missing_range");
    memory[7].data = bytes(desc);
    code[15] -= 4; // snapshot covers both words, mandatory prefix only one
    reject("missing_pair_binding");
    code[15] += 4;
    memory[8].data = bytes(data).first(sizeof(data)-1);
    reject("missing_range");
    memory[8].data = bytes(data);
    ++desc[2]; // identical address, different record count
    reject("missing_pair_binding");
    --desc[2];
    vertex.address += 256;
    reject("invalid_pair_draw");
    vertex.address = draw.base;
    memory[8].address = draw.base-4;
    reject("ambiguous_pair_program");

    // Same entry, different allocation contents and direct user slot.
    memory[8] = {0x7000,bytes(moved)};
    desc[0] = 0x7000;
    reject("missing_pair_binding");
    std::ranges::copy(desc,users.begin()+20);
    code[14] = 0xf4200d0e;
    slot = 20;
    run();
    for (unsigned start : {27u,57u}) {
        for (unsigned index : {18u,20u,23u,24u,25u,26u,28u}) {
            auto& word = code.at(start+index);
            const auto old = word;
            word ^= index == 23 || index == 26 ? 0x100u : index == 25 ? 4u : 1u;
            reject("unsupported vertex dataflow");
            word = old;
        }
    }
    for (unsigned index : {26u,56u}) {
        --code[index];
        reject("unsupported vertex dataflow");
        ++code[index];
    }
    code[87] += 16;
    reject("unconditional x4 coverage");
    code[87] -= 16;
    code[88] |= 0x100;
    reject("unconditional x4 coverage");
    code[88] = wait;
    code.insert(code.end()-3,0x7e0a026a);
    reject("unsupported vertex scalar dataflow");
    require(calls == 3);
}
