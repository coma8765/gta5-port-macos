// CPU-only. Build with the same flags and frontend as archive_smem_test.
#include "archive_pixel.hpp"
#include "archive_vertex.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <iostream>

namespace {
using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

unsigned exercise(bool vertex, uint64_t entry) {
    // Embed the code 256 bytes into its owning allocation. Both programs
    // load one DWORD via GETPC, ADD (literal), ADDC and an LGKM wait.
    Code code;
    if (vertex) code = {
        0x8710ff03,0xff,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
        0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1};
    const auto pc = code.size();
    code.insert(code.end(),{0xbe801f00,0x800000ff,256,0x82010180,
                            0xf4000300,0xfa000000,0xbf8cc07f});
    if (vertex) code.insert(code.end(),{0x7e0a020c,0xf80008cf,0x08050805,0xbf810000});
    else code.insert(code.end(),{0x7e00020c,0xf800180f,0,0xbf810000});

    constexpr unsigned start = 64;
    const auto target = start + pc + 1 + 256/4;
    Code storage(target+2);
    std::copy(code.begin(),code.end(),storage.begin()+start);
    storage[target] = 42;
    storage[target+1] = 93;
    const auto words = std::span(storage).subspan(start,code.size());
    const ps5::gpu::Snapshot memory[]{{entry-256,
        {reinterpret_cast<const uint8_t*>(storage.data()),storage.size()*4}}};
    auto read = [&](const RdnaProgram& program) {
        const auto stage = vertex ? vertex_msl(program,{entry,{},memory}) :
            pixel_msl(program,PixelRequest{.formats=9,.memory=memory,.base=entry});
        const auto bound = archive_graphics::bind(stage.reads,{},memory);
        if (bound.size() != 1) throw std::logic_error("expected one PC-relative read");
        return bound.front().data[0];
    };
    const RdnaInstructionDecoder decoder;
    const auto original = decoder.Decode(words);
    if (read(original) != 42) throw std::logic_error("wrong original literal");
    words[pc+2] = 260; // replace the second word of ADD in the borrowed span
    const auto updated = decoder.Decode(words);
    if (read(updated) != 93) throw std::logic_error("wrong rebound literal");
    auto stale = [&](const RdnaProgram& program) {
        try {
            const auto value = read(program);
            std::cerr << (vertex ? "vertex" : "pixel") << " reused stale literal " << +value << '\n';
            return 1u;
        } catch (const std::runtime_error& error) {
            if (!std::string_view(error.what()).contains("unverified program allocation")) throw;
            return 0u;
        }
    };
    auto failures = stale(original);
    words[pc+2] = 256;
    failures += stale(updated);
    storage[target] = 77; // data outside the decoded span may change
    if (read(original) != 77) throw std::logic_error("stale literal data");
    return failures;
}
}

int main() {
    unsigned failures = 0;
    for (auto entry : {0xffffff00ull,0x200001000ull})
        for (bool vertex : {false,true}) failures += exercise(vertex,entry);
    return failures != 0;
}
