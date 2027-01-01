#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("reloaded word mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe reloaded word");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    constexpr auto unknown = "unproven pixel scalar read path";
    for (Word half : {106u,107u}) {
        // The mandatory quad ends at byte 32. Reloading the same table
        // entry cannot establish even the adjacent four child bytes.
        const Code varying{
            0xf4080800,0xfa000010,wait,             // s32:35 via s0:1
            0xf4280910,0xfa000010,wait,             // s36:39 from [16,32)
            0x7e000227,0x7c0800f2,                  // initialize v0 and compare
            0xbe98246a,0xbf880007,                  // save s24:25, skip to restore
            0xf4080a00,0xfa000010,wait,             // s40:43
            0xf4200014u | (half << 6),0xfa000020,wait,
            0x7e000200u | half,0xbefe0418,          // replace v0 only on fallthrough
            0xf800180f,0x00000000,0xbf810000};
        reject(varying,52,unknown);
        auto bad = varying;
        bad[10] = 0xf4080800; // same destination as the mandatory parent
        bad[13] = 0xf4200010u | (half << 6);
        reject(bad,52,unknown);
        bad = varying;
        bad[11] += 16;
        reject(bad,40,unknown);
        bad = varying;
        bad[12] |= 0x100;
        reject(bad,40,unknown);
        bad = varying;
        bad[4] += 32; // higher exact upload still excludes [32,36)
        reject(bad,52,unknown);

        auto active = varying;
        active[8] = 0xbe98247e;
        auto empty = varying;
        empty[8] = 0xbe982480;
        const auto live = lower(active);
        const auto skip = lower(empty);
        check(skip.reads.size() == 2 && live.reads.size() == 4);
        check(live.reads[2].slot == live.reads[0].slot && live.reads[3].parent == 2 &&
              live.reads[3].bytes == 4 && live.reads[3].offset == 32 && live.reads[3].slot == 2);
        check(live.source.contains("r64 = b2[0]") && skip.source.contains("r24 = b1[3]") &&
              !skip.source.contains("b2["));
        check(skip.source.contains("uint4(r24, r24, r24, r24)") &&
              live.source.contains("uint4(r64, r64, r64, r64)"));
        bad = active;
        bad[12] |= 0x100;
        reject(bad,52,"scalar dataflow");
        bad = active;
        bad[15] |= 0x100;
        reject(bad,64,"scalar dataflow");

        const Word users[]{0x1000,0};
        std::array<Word,4> descriptor{0x2000,16u<<16,3,0x4dfac};
        const std::array<Word,4> prior{1,2,3,4};
        const std::array<Word,1> payload{5};
        Snapshot memory[]{{0x1010,bytes(descriptor)},{0x2010,bytes(prior)},{0x2020,bytes(payload)}};
        auto invalid = [&](std::string_view reason) {
            try { archive_graphics::bind(live.reads,users,memory); }
            catch (const Error& e) { check(e.reason == reason); return; }
            throw std::runtime_error("accepted incomplete word binding");
        };
        check(archive_graphics::bind(skip.reads,users,std::span(memory).first(2)).size() == 2);
        const auto bound = archive_graphics::bind(live.reads,users,memory);
        check(bound.size() == 3 && bound[2].data.size() == 4 && bound[2].data.data() == bytes(payload).data());
        memory[0].data = bytes(descriptor).first(15);
        invalid("missing_range");
        memory[0].data = bytes(descriptor);
        memory[2].data = bytes(payload).first(3);
        invalid("missing_range");
        memory[2].data = bytes(payload);
        descriptor[2] = 2;
        invalid("buffer_bounds");
    }
}
