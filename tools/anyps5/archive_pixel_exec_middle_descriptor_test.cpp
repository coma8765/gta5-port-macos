#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("middle descriptor mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe descriptor access");
}

int main() {
    // Only [80,96) is mandatory. The live arm needs a sampler immediately
    // below it and an image at the start of the same table. Use explicit
    // LOD zero to isolate the binding proof from derivative requirements.
    const Code varying{
        0xf4080c0e,0xfa000050,0xbf8cc07f, // s48:51 from s28:29
        0x7e000230,0x7e020280,0x7e040280,0x7c0800f2,
        0xbe98246a,0xbf880009,0x7e060280,
        0xf4080a0e,0xfa000040,           // s40:43
        0xf40c080e,0xfa000000,           // s32:39
        0xbf8cc07f,0xf09c0108,0x01480200,0xbf8c3f70,
        0xbefe0418,0xf800180f,0x02020202,0xbf810000};
    reject(varying,"unproven pixel scalar read path at byte 40");
    auto active = varying;
    active[7] = 0xbe98247e;
    auto empty = varying;
    empty[7] = 0xbe982480;
    const auto live = lower(active);
    const auto skip = lower(empty);
    check(skip.reads.size() == 1 && skip.samples.empty() && !skip.source.contains(".sample("));
    check(live.reads.size() == 3 && live.samples.size() == 1 &&
          live.samples.front() == Sample{{2,0},{1,0}});
    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<uint8_t,16> prior{}, sampler{};
    std::array<uint8_t,32> image{};
    Snapshot memory[]{{0x1050,prior},{0x1000,image},{0x1040,sampler}};
    check(archive_graphics::bind(skip.reads,users,std::span(memory).first(1)).size() == 1);
    const auto buffers = archive_graphics::bind(live.reads,users,memory);
    check(buffers.size() == 3);
    auto exact = [&](unsigned index, const auto& bytes) {
        const auto it = std::ranges::find(buffers,live.reads[index].slot,&Bound::slot);
        check(it != buffers.end() && it->data.data() == bytes.data() && it->data.size() == bytes.size());
    };
    exact(0,prior);
    exact(1,sampler);
    exact(2,image);
    auto pending = active;
    pending[14] |= 0x100; // lgkmcnt(1) cannot establish both descriptors
    reject(pending,"at byte 60");
    auto changed = active;
    changed[9] = 0xbe9d0380; // overwrite the high pointer word
    reject(changed,"at byte 40");
    for (unsigned n : {1u,2u}) {
        auto full = memory[n];
        memory[n].data = full.data.first(full.data.size()-4);
        try {
            archive_graphics::bind(live.reads,users,memory);
            throw std::runtime_error("accepted truncated descriptor");
        } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        memory[n] = full;
    }
}
