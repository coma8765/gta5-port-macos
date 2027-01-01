#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC descriptor mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (message.contains(reason) && (message.ends_with(where) || message.contains(where+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe conditional descriptor");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

constexpr Word lgkm = 0xbf8cc07f;
constexpr Word active = 0xbe98247e, empty = 0xbe982480, mixed = 0xbe98246a;
constexpr auto unknown = "unproven pixel scalar read path";

// The wave always binds the upper descriptor and a high pair. The
// complement copies the old v1 instead of touching the optional data.
static Code program(Word save, bool sibling) {
    Code code{
        0xf408080e,0xfa000010,lgkm,       // s32:35 via s28:29
        0xf4240910,0xfa000050,lgkm,       // s36:37 from [80,88)
        0x7e000224,0x7e020225,0x7c0800f2,
        save,0xbf880000,
        0xf408010e,0xfa000010};           // s4:7, same descriptor
    if (sibling) code.insert(code.end(),{0xf408020e,0xfa000030}); // s8:11
    code.insert(code.end(),{lgkm,0xf4300c02,0xfa000000}); // s48:63 from [0,64)
    if (sibling) code.insert(code.end(),{0xf4200a04,0xfa000008}); // s40
    code.insert(code.end(),{lgkm,0x7e00023f});
    if (sibling) code.push_back(0x7e020228);
    code[10] += code.size()-11;
    code.insert(code.end(),{0x8afe7e18,0xbf880001,0x7e000301,
                            0xbefe0418,0xf800180f,0x01000100,0xbf810000});
    return code;
}

static void exercise(bool sibling) {
    const auto selected = lower(program(active,sibling));
    const auto skipped = lower(program(empty,sibling));
    reject(program(mixed,sibling),44,unknown);
    check(skipped.reads.size() == 2 && skipped.reads[1].offset == 80);
    check(selected.reads.size() == (sibling ? 6 : 4));
    check(selected.reads[2].slot == selected.reads[0].slot);
    const unsigned index = sibling ? 4 : 3;
    const auto& wide = selected.reads[index];
    check(wide.parent == 2 && wide.offset == 0 && wide.bytes == 64 &&
          wide.slot != selected.reads[1].slot);
    if (sibling) {
        check(selected.reads[3].offset == 48 && selected.reads[3].slot != selected.reads[2].slot);
        check(selected.reads[5].parent == 3 && selected.reads[5].offset == 8 &&
              selected.reads[5].bytes == 4);
    }

    auto bad = program(active,sibling);
    const unsigned drain = sibling ? 15 : 13;
    bad[drain] |= 0x100;
    reject(bad,4*(drain+1),"scalar dataflow");
    bad = program(active,sibling);
    const unsigned last = sibling ? 20 : 16;
    bad[last] |= 0x100;
    reject(bad,4*(last+1),"scalar dataflow");
    bad[9] = empty;
    check(lower(bad).reads.size() == 2);

    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<Word,4> parent{0x2000,16u<<16,6,0x4dfac}, other{0x3000,16u<<16,1,0x4dfac};
    std::array<uint8_t,64> data{};
    Snapshot memory[]{{0x1010,bytes(parent)},{0x2050,std::span(data).first(8)},
                      {0x2000,data},{0x1030,bytes(other)},{0x3008,std::span(data).first(4)}};
    const auto all = std::span(memory).first(sibling ? 5 : 3);
    check(archive_graphics::bind(skipped.reads,users,all.first(2)).size() == 2);
    check(archive_graphics::bind(selected.reads,users,all).size() == all.size());
    for (unsigned n = 2; n < all.size(); ++n) {
        auto short_read = all[n].data;
        all[n].data = short_read.first(short_read.size()-1);
        try { archive_graphics::bind(selected.reads,users,all); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range");
            all[n].data = short_read;
            continue;
        }
        throw std::runtime_error("accepted a short optional binding");
    }
}

static void isolate() {
    // With a direct restore the mandatory reload alone is legal. Its
    // child still needs independent coverage, even below the high pair.
    auto code = program(mixed,false);
    code.erase(code.begin()+18,code.begin()+21);
    reject(code,56,unknown);
    code.erase(code.begin()+14,code.begin()+18);
    code.insert(code.begin()+14,0x7e000204);
    code[10] -= 3;
    const auto local = lower(code);
    check(local.reads.size() == 3 && local.reads[2].slot == local.reads[0].slot);
    code[12] = 0xfa000000; // adjacent low quad is not a table prefix
    reject(code,44,unknown);
    code[9] = active;
    const auto selected = lower(code);
    check(selected.reads.size() == 3 && selected.reads[2].offset == 0 &&
          selected.reads[2].slot != selected.reads[0].slot);
    code[9] = empty;
    check(lower(code).reads.size() == 2);
    code[9] = mixed;
    code[12] = 0xfa000010;
    code[11] = 0xf408010d; // same offset through another user pair
    reject(code,44,unknown);
}

static void sampler() {
    constexpr Word vm = 0xbf8c3f70;
    Code code{
        0x7e0802f0,0x7e0a02f0,
        0xf408080e,0xfa000010,lgkm,0xf09c0108,0x01040004,vm,
        0x7c0800f2,mixed,0xbf880006,
        0xf408040e,0xfa000000,lgkm,0xf09c0108,0x00820004,vm,
        0xbefe0418,0xf800180f,0,0xbf810000};
    reject(code,44,unknown);
    code[9] = empty;
    const auto skip = lower(code);
    check(skip.reads.size() == 1 && skip.reads[0].offset == 16 && skip.samples.size() == 1);
    code[9] = active;
    const auto live = lower(code);
    check(live.reads.size() == 2 && live.reads[1].offset == 0 && live.samples.size() == 2 &&
          live.samples[0] == Sample{{-1,16},{0,0}} && live.samples[1] == Sample{{-1,8},{1,0}});
    code[13] |= 0x100;
    reject(code,56,"");
}

int main() {
    sampler();
    isolate();
    exercise(false);
    exercise(true);
}
