// Standalone CPU control. Use archive_bindings_test's include flags and link frontend.
#include "archive_vertex.hpp"
#include <bit>

namespace {
using namespace archive_graphics;
using ps5::gpu::Snapshot;
using Code = std::vector<uint32_t>;
constexpr uint32_t wait = 0xbf8cc07f;

MetalStage lower(const Code& body, VertexState state = {}) {
    // Count extraction, connectivity, full vertex EXEC, then POS0 from v5/v8.
    Code code{0x8710ff03,255,0x9391ff03,0x80008,0x8f128c11,0x887c1012,0xbf900009,
              0x819211c0,0x90fe12c1,0xf8000941,0,0xbf8cff0f,0x819210c0,0x90fe12c1};
    code.insert(code.end(),body.begin(),body.end());
    code.insert(code.end(),{0xf80008cf,0x08050805,0xbf810000});
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),state);
}

void reject(const Code& body, unsigned index) {
    try { (void)lower(body); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(56+4*index) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe branch at word " + std::to_string(index));
}

void indirect() {
    const Code body{
        0xf4080a04,0xfa000010,wait,     // pointer s8 -> descriptor s40
        0xf4280b14,0xfa000020,wait,     // comparison record s44
        0x7c0900f9,0x8686002c,          // implicit VCC = s44 > 0
        0xbf860002,0x7e0a02f2,0xbf820007,
        0xf4080c04,0xfa000010,wait,     // reload descriptor into s48
        0xf4280d18,0xfa000010,wait,     // previous record into s52
        0x7e0a0235};                    // v5 = s53
    const auto stage = lower(body);
    if (stage.reads.size() != 4 || stage.reads[0].slot != stage.reads[2].slot ||
        !stage.source.contains("r0 = 1065353216u;") || !stage.source.contains("r1 = b2[1];") ||
        !stage.source.contains("(!(rdna_compare(b1[0], 0u, 4u))) ? r1 : r0"))
        throw std::runtime_error("incorrect VCCZ join");
    std::array<uint32_t,2> users{0x1000,0};
    std::array<uint32_t,4> descriptor{0x2000,16u<<16,3,0x4dfac}, control{}, payload{0,42};
    auto bytes = [](const auto& x) {
        return std::span{reinterpret_cast<const uint8_t*>(x.data()),sizeof(x)};
    };
    Snapshot memory[]{{0x1010,bytes(descriptor)},{0x2020,bytes(control)},{0x2010,bytes(payload)}};
    auto missing = [&](std::span<const Snapshot> ranges) {
        try { (void)archive_graphics::bind(stage.reads,users,ranges); }
        catch (const ps5::gpu::Error& e) { if (std::string_view(e.reason) == "missing_range") return; throw; }
        throw std::runtime_error("missing active binding");
    };
    for (uint32_t bits : {0u,1u,0x80000000u,0xbf800000u,0x7fc00000u,0x3f800000u}) {
        control[0] = bits;
        const bool skip = std::bit_cast<float>(bits) > 0;
        const auto limited = std::span(memory).first(2);
        if (!skip) missing(limited);
        const auto bound = archive_graphics::bind(stage.reads,users,skip ? limited : std::span(memory));
        if (bound.size() != 3 || bound.back().data.data() != bytes(skip ? control : payload).data())
            throw std::runtime_error("incorrect selected record");
    }
    missing(std::span(memory).first(1));
    missing(std::span(memory).subspan(1));
    auto change = [&](unsigned word, unsigned delta, unsigned stop) {
        auto bad = body;
        bad[word] ^= delta;
        reject(bad,stop);
    };
    change(2,256,3);   // pending descriptor
    change(5,256,6);   // pending comparison
    change(7,1,11);    // wrong comparison component
    change(12,16,11);  // different descriptor
    change(13,256,13); // pending reload
    change(14,2,14);   // stale descriptor source
    change(15,4,14);   // nonadjacent payload
    change(16,256,16); // pending payload
    for (auto reg : {48u,53u}) {
        auto bad = body;
        bad.push_back(0x7e0a0200 | reg);
        reject(bad,18);
    }
    auto replaced = body;
    replaced.insert(replaced.end(),{0xbeb50381,0x7e0a0235}); // common replacement s53 = 1
    if (!lower(replaced).source.contains("r3 = 1u;"))
        throw std::runtime_error("lost common replacement");
    auto stale = body;
    stale.insert(stale.begin()+8,0xbeeb0380); // replace VCC high
    reject(stale,9);
}

// A mandatory duplicate covers the binding, but cannot determine which
// definition the common consumer sees before that second issue.
void duplicate_after_join() {
    const Code body{
        0xf4200a04,0xfa000008,wait,0x7c1a50f9,0x86860080, // VCC = 0 != s40
        0xbea80381,0xbf870003,                            // incoming s40 = 1
        0xf4000a06,0xfa000014,wait,                       // conditional s40
        0x7e0a0228,                                       // joined v5 = s40
        0xf4000a46,0xfa000014,wait,0x7e100229};           // mandatory s41, v8 = s41
    reject(body,7);
    std::array<uint32_t,6> users{0x1000,16u<<16,1,0x4dfac,0x2000,0};
    std::array<uint32_t,4> control{};
    std::array<uint8_t,4> payload{42,0,0,0};
    Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(control.data()),sizeof(control)}},
                      {0x2014,payload}};
    for (bool skip : {true,false}) {
        control[2] = skip ? 0x3f800000u : 0u;
        const auto stage = lower(body,{0,users,memory});
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        if (stage.reads.size() != (skip ? 2u : 3u) || bound.size() != 2 ||
            bound.back().data.data() != payload.data() ||
            !stage.source.contains(skip ? "r0 = 1u;" : "r0 = b4[0];") ||
            !stage.source.contains("r1 = b4[0];"))
            throw std::runtime_error("incorrect VCCNZ duplicate or reaching word");
        try { (void)archive_graphics::bind(stage.reads,users,std::span(memory).first(1)); }
        catch (const ps5::gpu::Error& e) {
            if (std::string_view(e.reason) == "missing_range") continue;
            throw;
        }
        throw std::runtime_error("missing mandatory duplicate");
    }
}
}

int main() {
    indirect();
    duplicate_after_join();
}
