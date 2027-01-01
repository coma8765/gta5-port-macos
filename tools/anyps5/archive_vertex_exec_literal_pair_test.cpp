#include "archive_vertex.hpp"
#include <iostream>

namespace {
using namespace archive_graphics;
using Word = uint32_t;
using Code = std::vector<Word>;

Code fixture() {
    // Generate NGG connectivity and vertex masks using s20:22.
    return {
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        0x36061081,0x7d840680, // (instance & 1) == 0
        0xbe98246a,0xbf88000b, // save s24:25, EXECZ to restore
        0xf4241a84,0xfa000008, // private VCC pair from s8:11
        0xbe9a03ff,0x40000000,0xbe9b03ff,0x40800000, // s26 = 2, s27 = 4
        0xbf8cc07f,
        0x100ad4f9,0x8686061a,0x1010d6f9,0x8686061b, // replace id and instance
        0xbefe0418,0xf4240604,0xfa000008, // restore then mandatory pair
        0xbf8cc07f,0x7e0c0218,0x7e0e0219,
        0xf80008cf,0x07060805,0xbf810000
    };
}

MetalStage translate(const Code& code, VertexState state = {}) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),state);
}
void reject(const Code& code, unsigned index, VertexState state = {}) {
    try {
        (void)translate(code,state);
    } catch (const std::runtime_error& e) {
        if (std::string(e.what()).contains("at byte " + std::to_string(4*index) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted invalid EXEC pair at word " + std::to_string(index));
}

void covered() {
    const auto stage = translate(fixture());
    if (stage.reads.size() != 1 || !stage.reads[0].prefix() || stage.reads[0].sgpr ||
        stage.reads[0].offset != 8 || stage.reads[0].bytes != 8 || !stage.buffers.empty())
        throw std::runtime_error("changed mandatory demand");
    for (auto part : {"r0 = 1u & inst;", "r1 = (0u == r0) ? b0[2] : 0u;",
                      "r2 = (0u == r0) ? b0[3] : 0u;",
                      "r3 = as_type<uint>(as_type<float>(1073741824u) * as_type<float>(r1));",
                      "r4 = as_type<uint>(as_type<float>(1082130432u) * as_type<float>(r2));",
                      "r5 = (0u == r0) ? r3 : id;", "r6 = (0u == r0) ? r4 : inst;",
                      "r7 = b0[2];", "r8 = b0[3];"})
        if (!stage.source.contains(part)) throw std::runtime_error(part);

    std::array<Word,4> users{0x1000,16u << 16,1,0x4dfac};
    std::array<uint8_t,16> a{}, b{};
    const ps5::gpu::Snapshot memory[]{{0x1000,a},{0x2000,b}};
    for (auto& block : memory) {
        users[0] = block.address;
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        if (bound.size() != 1 || bound.front().data.data() != block.data.data() ||
            bound.front().data.size() != 16) throw std::runtime_error("stale binding");
    }
    users[0] = 0x3000;
    try {
        (void)archive_graphics::bind(stage.reads,users,memory);
    } catch (const ps5::gpu::Error& e) {
        if (std::string_view(e.reason) == "missing_range") return;
        throw;
    }
    throw std::runtime_error("missing mandatory pair accepted");
}

void unproven_view() {
    // The unconditional pair covers byte zero through eleven. It says
    // nothing about the separate XYZW view selected by the lane test.
    auto code = fixture();
    code.resize(14);
    code.insert(code.end(),{0xf4241a84,0xfa000004,0xbf8cc07f,0x7d880a6b,
        0xbe98246a,0xbf880007,0xe00c2000,0x80030c05,
        0xf4201a84,0xfa000000,0xbf8cc07f,0x7e140c6a,0xbf8c3f70,
        0xbefe0418,0xf80008cf,0x08050805,0xbf810000});
    const Word users[]{0x1000,16u << 16,1,0x4dfac};
    Word words[4]{};
    const ps5::gpu::Snapshot snapshot[]{{0x1000,{reinterpret_cast<const uint8_t*>(words),sizeof(words)}}};
    for (Word limit : {0u,1u,4u}) {
        words[2] = limit;
        reject(code,22,{.users=users,.memory=snapshot,.vertex_count=4});
    }
}
}

int main() {
    covered();
    unproven_view();
    auto change = [](unsigned at, Word value, unsigned stop = 18) {
        auto code = fixture();
        code.at(at) = value;
        reject(code,stop);
    };
    change(15,0xbeea0380,16); // stale comparison
    change(17,0xbf880009,17); // EXECZ skips to a product
    change(29,0xbefe041a,17); // wrong restore
    // Keep the consumers consistent with the changed literal destinations.
    for (Word reg : {25u,11u,26u}) { // saved high word, descriptor, duplicate literal
        auto alias = fixture();
        alias[22] = 0xbe8003ffu | (reg << 16);
        alias[28] = 0x86860600u | reg;
        reject(alias,18);
    }
    change(24,0xbf8cc17f); // partial wait
    change(26,0x8686061b); // wrong literal
    change(27,0x1010d4f9); // read low half twice
    change(30,0xf4240606); // another descriptor
    change(31,0xfa000000); // different bytes
    change(32,0xbf8cc17f,33); // second load has its own wait
    for (Word reg : {26u,27u,106u,107u}) change(33,0x7e0c0200u | reg,33);
    auto code = fixture();
    code.insert(code.begin()+16,{0xbf068080,0xbf840011}); // outer bypass skips the reload
    reject(code,20);
    code = fixture();
    code.erase(code.begin()+30,code.begin()+33);
    reject(code,18);
    std::cout << "EXEC pair controls passed\n";
}
