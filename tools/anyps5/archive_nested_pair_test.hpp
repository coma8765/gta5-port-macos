#pragma once

// Two uniform VCCZ alternatives each fetch X, then NLT narrows EXEC.
// Both nested x2 loads must borrow the existing direct prefix at s24.
static void nested_pair_translation() {
    constexpr Word wait = 0xbf8cc07f;
    WordBuffer vertex{0x8000,{
        0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
        0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1,
        0xf4080c12,0xfa000050,wait,0xf4200d0c,0xfa000de4,wait,
        0xf4080a04,0xfa000000,wait,0xf4200b14,0xfa000010,wait,
        0x7c1a58f9,0x8686b080,0xbeea0430,0xbf86001e}};
    auto& code = vertex.words;
    auto arm = [&](Word d, Word offset, Word use) {
        const auto base = d/2;
        code.insert(code.end(),{
            0x7e0c02f2,0xf4080004u | d<<6,0xfa000020,0xf4080004u | (d+4)<<6,0xfa000030,wait,
            0xf4280000u | (d+8)<<6 | base,0xfa000000,0xf4241a80u | base,0xfa000040,
            0xf42c0000u | base,0xfa000000u | offset,wait,
            0x7e0a0f06,0xe0002000,0x80000505u | ((d+4)/4)<<16,0xbf8c3f70,
            0x7c1d00f9,0x86060005,0xbe96246a,0xbf880007,
            0xf4080f12,0xfa000050,wait,0xf4241a9e,0xfa000de0,wait,use,0xbefe0416});
    };
    arm(12,160,0x7e0a026a);
    code.push_back(0xbf82001d);
    arm(24,96,0x7e0a026b);
    code.insert(code.end(),{0xf80008cf,0x08050805,0xbf810000});

    std::array<Word,30> users{};
    users[0] = 0x1000;
    users[28] = 0x5000;
    std::array<Word,4> desc{0x6000,16u<<16,224,0x4dfac};
    std::ranges::copy(desc,users.begin()+16);
    const std::array<Word,4> control{0x2000,16u<<16,2,0x4dfac}, table{0x3000,16u<<16,12,0x4dfac};
    const std::array<Word,4> indexed{0x4000,4u<<16,2,0x14204};
    std::array<Word,1> gate{};
    std::array<uint8_t,32> selected{};
    std::array<uint8_t,0xde8> data{};
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    Snapshot memory[]{{0x1000,bytes(control)},{0x2010,bytes(gate)},{0x1020,bytes(table)},
        {0x1030,bytes(indexed)},{0x3000,bytes(table)},{0x3040,bytes(table).first(8)},
        {0x3060,selected},{0x5050,bytes(desc)},{0x6000,data}};
    VertexState draw{.base=vertex.address,.users=users,.memory=memory,.vertex_count=3};
    unsigned expected_slot = 16;
    auto run = [&] {
        draw.with_linked_pairs(vertex,[&](const MetalStage& stage, std::span<const Bound> buffers) {
            require(stage.reads.size() == 14);
            const auto slot = stage.reads[1].slot;
            const auto b = std::ranges::find(buffers,slot,&Bound::slot);
            require(b != buffers.end() && b->data.data() == memory[8].data.data());
            require(slot == expected_slot && b->data.size() == data.size());
            // Both generated alternatives must keep both predicates on
            // each word. The other x8 range is absent from this draw.
            for (bool right : {false,true}) {
                const std::string gate = right ? "(!(rdna_compare(0u, b1[0], 13u)))" :
                                                 "(rdna_compare(0u, b1[0], 13u))";
                const auto guard = gate + " && (rdna_compare(word" + (right ? "296" : "176") +
                                   "_0, 0u, 14u)) ? b" + std::to_string(slot);
                for (unsigned word : {888u,889u})
                    require(stage.source.contains(guard + "[" + std::to_string(word) + "] : 0u"));
            }
        });
    };
    auto invalid = [](auto op, std::string_view why) {
        try { op(); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).contains(why)) return;
            throw;
        }
        throw std::runtime_error("accepted unverified nested pair");
    };
    invalid([&] { vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw); },
            "unconditional x2 coverage");
    run();
    gate[0] = 0x3f800000;
    memory[6].address = 0x30a0;
    run();

    // Only the last DWORD is logically requested. A shorter direct
    // prefix cannot supply the pair even if the snapshot still can.
    code[18] -= 4;
    rejects("missing_pair_binding",run);
    code[18] += 4;
    memory[8].data = bytes(data).first(data.size()-1);
    rejects("missing_range",run);
    memory[8].data = data;
    desc[2]++;
    rejects("missing_pair_binding",run);
    desc[2]--;
    vertex.address += 256;
    rejects("invalid_pair_draw",run);
    vertex.address = draw.base;
    memory[8].address = draw.base-4;
    rejects("ambiguous_pair_program",run);
    memory[8].address = 0x6000;

    // Reuse the entry with new program bytes, user slot and backing.
    std::array<uint8_t,0xde8> moved{};
    memory[8] = {0x7000,moved};
    desc[0] = 0x7000;
    std::ranges::copy(desc,users.begin()+20);
    code[17] = 0xf4200d0e;
    expected_slot = 20;
    run();
    // Neither a redirected outer vote nor a jump into the other arm
    // can authorize reusing its descriptor.
    for (unsigned index : {29u,59u}) {
        --code[index];
        invalid(run,"unsupported vertex dataflow");
        ++code[index];
    }
    for (unsigned start : {30u,60u}) {
        // Wrong X, EXECZ target, descriptor wait, pair wait or restore.
        for (unsigned index : {18u,20u,23u,26u,28u}) {
            const auto old = code.at(start+index);
            code[start+index] ^= index == 23 || index == 26 ? 0x100u : 1u;
            invalid(run,"unsupported vertex dataflow");
            code[start+index] = old;
        }
        // Even on the opposite outer vote, no arm may acquire a new
        // range beyond the mandatory prefix.
        code[start+25] += 4;
        rejects("missing_pair_binding",run);
        code[start+25] -= 4;
    }
    code.insert(code.end()-3,0x7e0a026a); // VCC_LO cannot escape the join
    invalid(run,"unsupported vertex scalar dataflow at byte 356");
}
