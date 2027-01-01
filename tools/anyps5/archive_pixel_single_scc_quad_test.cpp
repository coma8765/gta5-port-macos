#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("single SCC quad mismatch at line "+std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),9);
}

static void reject(const Code& code, unsigned pc, std::string_view why) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message = e.what();
        if (!message.contains(why) || !message.contains("at byte "+std::to_string(pc))) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe single SCC quad");
}

// Keep the mandatory prefix identical. Model each path separately, then
// put the optional load behind a single varying mask-derived SCC0 exit.
enum class Path { skip, live, varying };

static Code program(bool table, Word offset, Path path) {
    constexpr Word wait = 0xbf8cc07f;
    Code code;
    if (table) code = {0xf4080b0e,0xfa000040,wait}; // s44:47 from s28:29 + 64
    const Word base = table ? 22 : 10;
    code.insert(code.end(),{0xf4280800u | base,0xfa000030,wait}); // mandatory s32:35
    if (path != Path::live)
        code.insert(code.end(),{0x7c020480,0x8ab06a7e,0xbf840000,0xbefe0430});
    if (path != Path::skip) {
        // Both s24:27 and the higher VCC pair are optional on the varying path.
        code.insert(code.end(),{0xf4280600u | base,0xfa000000u + offset,
                                0xf4241a80u | base,0xfa000070,wait});
    }
    const Word src = path == Path::skip ? 32 : 24;
    for (Word n=0; n<4; ++n) code.push_back(0x7e000200u | (src+n) | (n<<17));
    code.insert(code.end(),{0xf800180f,0x03020100,0xbf810000});
    if (path != Path::live) {
        const unsigned edge = table ? 8 : 5;
        code[edge] += code.size()-edge-1;
        code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    }
    return code;
}

static void exercise(bool table, Word offset) {
    const unsigned prefix = table ? 6 : 3;
    reject(program(table,offset,Path::varying),4*(prefix+4),"unproven pixel scalar read path");
    auto code = program(table,offset,Path::live);
    const auto active = lower(code);
    const auto skipped = lower(program(table,offset,Path::skip));
    check(skipped.source.contains("discard_fragment()") && !active.source.contains("discard_fragment()"));
    check(skipped.reads.size()==1u+table && active.reads.size()==3u+table);
    const auto& before = skipped.reads[table];
    const auto& quad = active.reads[table+1];
    check(before.offset==48 && before.bytes==16 && before.prefix()!=table);
    check(quad.offset==offset && quad.bytes==16 && quad.parent==(table ? 0 : -1));
    const auto slot = "b"+std::to_string(quad.slot);
    for (unsigned n=0; n<4; ++n) {
        const auto name = "r"+std::to_string(4*(prefix+5+n));
        check(active.source.contains(name+" = "+slot+"["+std::to_string((table ? 0 : offset/4)+n)+"];"));
    }
    auto bad = code;
    bad[prefix+4] |= 0x100;
    reject(bad,4*(prefix+5),"scalar dataflow");
    bad = code;
    bad.insert(bad.begin()+prefix,table ? 0xbeaf0380 : 0xbe970380); // replace last descriptor word
    reject(bad,4*(prefix+1),"scalar dataflow");
    if (table) {
        bad = code;
        bad[2] |= 0x100;
        reject(bad,12,"scalar dataflow");
    }

    std::array<Word,30> users{};
    users[28]=0x1000;
    std::array<Word,4> descriptor{0x2000,16u<<16,8,0x4dfac};
    std::ranges::copy(descriptor,users.begin()+20);
    std::array<uint8_t,120> data{};
    const auto bytes = std::span(data);
    Snapshot memory[]{
        {0x1040,{reinterpret_cast<const uint8_t*>(descriptor.data()),16}},
        {table ? 0x2030u : 0x2000u,table ? bytes.subspan(48,16) : bytes.first(64)},
        {0x2000u+offset,bytes.subspan(offset,16)},
        {0x2070,bytes.last(8)}};
    auto resolve = [&](const PixelStage& stage, std::span<const Snapshot> snapshots) {
        return archive_graphics::bind(stage.reads,users,snapshots);
    };
    const auto mandatory = std::span(memory).first(2);
    auto minimal = resolve(skipped,mandatory);
    check(minimal.back().data.size()==(table ? 16 : 64));
    auto missing = [&](std::span<const Snapshot> snapshots) {
        try { resolve(active,snapshots); }
        catch (const Error& e) { check(std::string_view(e.reason)=="missing_range"); return; }
        throw std::runtime_error("accepted missing quad");
    };
    missing(mandatory);
    // Direct reads need one continuous prefix. Indirect reads use only
    // their own spans, even with the later pair at a higher offset.
    if (!table) {
        missing(memory);
        memory[1].data=bytes;
    }
    auto full = std::span(memory).first(table ? 4 : 2);
    const auto bound = resolve(active,full);
    check(bound.size()==(table ? 4 : 1));
    if (table) {
        memory[2].data=bytes.subspan(offset,15);
        missing(full);
        memory[2].data=bytes.subspan(offset,16);
        descriptor[0]=0x3000;
    } else {
        memory[1].data=bytes.first(offset+15);
        missing(full);
        memory[1].data=bytes;
        users[20]=0x3000;
    }
    missing(full);
    // Rebind only the mandatory part. Stale optional bytes from the old
    // address must not satisfy the live read at the new address.
    memory[1].address=table ? 0x3030 : 0x3000;
    memory[1].data=table ? bytes.subspan(48,16) : bytes.first(64);
    check(resolve(skipped,mandatory).size()==1u+table);
    missing(full);
}

int main() {
    exercise(false,76);
    exercise(false,80);
    exercise(true,80);
}
