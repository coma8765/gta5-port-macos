#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("wide EXEC payload mismatch at line " + std::to_string(at.line()));
}

using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f;
constexpr Word active = 0xbea8247e, empty = 0xbea82480, varying = 0xbea8246a;

static auto lower(const Code& words) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
}

static void reject(const Code& words, unsigned pc, bool unresolved = false) {
    try { lower(words); }
    catch (const std::runtime_error& e) {
        const std::string_view message = e.what();
        const auto where = "at byte " + std::to_string(pc);
        if (!message.ends_with(where) && !message.contains(where + " ")) throw;
        if (unresolved && !message.contains("unproven pixel scalar read path")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe EXEC payload");
}

static void exercise(unsigned offset, bool indirect) {
    // s40:41 saves EXEC. Use the final word of s48:63 before restore.
    auto code = [&](Word save) {
        Code words{0x7e000280,0x7d840480,save,0xbf880004};
        if (indirect) {
            words[3] += 3;
            words.insert(words.end(),{0xf4080800,0xfa000000,drain});
        }
        words.insert(words.end(),{indirect ? 0xf4300c10u : 0xf4300c00u,0xfa000000u+offset,
            drain,0x7e00023f,0xbefe0428,0xf800180f,0,0xbf810000});
        return words;
    };
    const auto skipped = lower(code(empty));
    check(skipped.reads.empty() && !skipped.source.contains("[[buffer("));
    const auto stage = lower(code(active));
    check(stage.reads.size() == 1u+indirect);
    const auto& read = stage.reads.back();
    check(read.offset == offset && read.bytes == 64 && read.parent == (indirect ? 0 : -1));
    const unsigned length = offset+64;
    std::array<Word,4> descriptor{0x4000,16u<<16,length/16,0x4dfac};
    const Word pointer[]{0x2000,0};
    std::vector<uint8_t> data(length);
    data.back() = 73;
    Snapshot memory[]{{0x4000,data},{0x2000,{reinterpret_cast<const uint8_t*>(descriptor.data()),16}}};
    auto resolve = [&] {
        const std::span<const Word> users = indirect ? std::span<const Word>(pointer)
                                                    : std::span<const Word>(descriptor);
        return archive_graphics::bind(stage.reads,users,memory);
    };
    const auto bound = resolve();
    const auto bytes = bound.back().data;
    check(bytes.size() == (indirect ? 64 : length) && bytes.back() == 73);
    auto invalid = [&](std::string_view reason) {
        try { resolve(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted truncated payload");
    };
    memory[0].data = std::span(data).first(length-1);
    invalid("missing_range");
    memory[0].data = data;
    --descriptor[2];
    invalid("buffer_bounds");

    auto bad = code(active);
    const unsigned load = indirect ? 7 : 4;
    bad[load+2] |= 0x100; // lgkmcnt(1) leaves the last word pending
    reject(bad,4*(load+3));
    bad = code(active);
    bad.insert(bad.begin()+load,indirect ? 0xbea30380 : 0xbe830380);
    ++bad[3];
    reject(bad,4*(load+1));
    if (indirect) {
        bad = code(active);
        bad[6] |= 0x100;
        reject(bad,4*load);
    }
    reject(code(varying),16,true);
    bad = code(varying);
    if (indirect) {
        // Mandatory x4 parent and a higher, disjoint x2 child. The local
        // reload may reuse the parent, but the child is an exact span.
        bad.insert(bad.begin(),{0xf4080900,0xfa000000,drain,0xf4240b12,0xfa000838,drain});
        reject(bad,4*(load+6),true);
        bad[10] |= 1; // different table pointer
        reject(bad,40,true);
    } else if (offset) {
        // A shorter mandatory prefix cannot cover a high optional range.
        bad.insert(bad.begin(),{0xf4280b00,0xfa000430,drain});
        reject(bad,4*(load+3),true);
    }
    bad = code(active);
    bad[load+4] = 0xbefe042a; // restore a different pair
    reject(bad,12);
}

int main() {
    exercise(0,false);
    exercise(1952,false);
    exercise(704,true);
}
