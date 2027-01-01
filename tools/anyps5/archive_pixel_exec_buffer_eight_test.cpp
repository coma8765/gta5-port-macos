#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;
constexpr uint32_t lgkm = 0xbf8cc07f, mixed = 0xbe98246a, full = 0xbe98247e, empty = 0xbe982480;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC x8 mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (message.ends_with(where) || message.contains(where+" ")) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe EXEC x8");
}

int main() {
    // A late mandatory word supplies exactly [0,64). The arm reads
    // [32,64) and [0,16) in separate scalar batches.
    const Code late{
        0x7e000280,0x7e020281,0x7d820480,mixed,0xbf88000f,
        0xf42c0802,0xfa000020,lgkm,
        0x7e000220,0x7e000221,0x7e000222,0x7e000223,
        0x7e000224,0x7e000225,0x7e000226,0x7e000227,
        0xf4280a02,0xfa000000,lgkm,0x7e02022b,
        0xbefe0418,0xf4200b02,0xfa00003c,lgkm,
        0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(late);
    check(stage.reads.size() == 1 && stage.reads[0].prefix() && stage.reads[0].sgpr == 4 &&
          stage.reads[0].offset == 60 && stage.reads[0].bytes == 4);
    check(stage.source.contains("eight84 = b4;") && stage.source.contains("join80_0 = p8 ? r60 : r0;") &&
          stage.source.contains("join80_1 = p8 ? r76 : r4;"));
    for (unsigned n = 0; n < 8; ++n) {
        const auto name = "p20_" + std::to_string(n);
        check(stage.source.contains(name + " = (p8) ? eight84[" + std::to_string(8+n) + "] : 0u;"));
        check(stage.source.contains("r" + std::to_string(32+4*n) + " = " + name + ";"));
        auto bad = late;
        bad[7] |= 0x100;
        bad[8] += n;
        reject(bad,20);
    }
    std::array<uint32_t,8> users{0,0,0,0,0x1000,16u<<16,4,0x4dfac};
    std::array<uint8_t,64> data{};
    ps5::gpu::Snapshot memory[]{{0x1000,data}};
    check(archive_graphics::bind(stage.reads,users,memory).front().data.size() == 64);
    auto missing = [&] {
        try { archive_graphics::bind(stage.reads,users,memory); }
        catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted missing prefix");
    };
    memory[0].data = std::span(data).first(63);
    missing();
    memory[0].data = data;
    users[4] += 0x1000;
    missing();
    memory[0].address = users[4];
    check(archive_graphics::bind(stage.reads,users,memory).size() == 1);

    // A raw read from the same entry already occupies slot four.
    auto occupied = late;
    occupied.insert(occupied.begin(),{0xf4080c02,0xfa000000,lgkm});
    const auto remapped = lower(occupied);
    check(remapped.reads.size() == 2 && remapped.reads[1].slot != 4 &&
          remapped.source.contains("eight96 = b" + std::to_string(remapped.reads[1].slot) + ";"));

    auto bad = late;
    bad.insert(bad.begin()+21,{0xf4080100,0xfa000000,lgkm}); // replaces the descriptor
    reject(bad,20);
    bad = late;
    bad.insert(bad.begin()+21,0xbf820002); // future owner can be bypassed
    reject(bad,20);
    bad = late;
    bad[22] -= 4;
    reject(bad,20);
    bad = late;
    bad[21] += 2;
    reject(bad,20);
    bad = late;
    bad[18] |= 0x100;
    reject(bad,20);
    bad = late;
    bad[17] += 64;
    reject(bad,20);
    bad = late;
    bad[20] += 2;
    reject(bad,16);
    bad = late;
    bad[2] = 0x7d040480; // signed comparison
    reject(bad,20);
    bad = late;
    bad.insert(bad.begin()+24,0x7e000220);
    reject(bad,96);
    auto fixed = late;
    fixed[3] = full;
    check(lower(fixed).reads.size() == 3);
    fixed[3] = empty;
    check(lower(fixed).reads.size() == 1);

    // An earlier mandatory pair covers the x8 and a VCC low word.
    // Both issues precede one drain with unrelated vector work in flight.
    const Code prior{
        0xf4240b02,0xfa000034,lgkm,0x7e000280,0x7e020281,
        0x7c1c0480,mixed,0xbf880008,
        0xf42c0802,0xfa000010,0xf4201a82,0xfa000030,
        0x7e040281,lgkm,0x7e000227,0x7e02026a,
        0xbefe0418,0xf800180f,0x01000100,0xbf810000};
    const auto shared = lower(prior);
    check(shared.reads.size() == 1 && shared.source.contains("p32_7 = p20 ? b4[11] : 0u;") &&
          shared.source.contains("p40 = p20 ? b4[12] : 0u;") &&
          shared.source.contains("r56 = p32_7;") && shared.source.contains("r60 = p40;"));
    bad = prior;
    bad[1] -= 12; // enough for x8 alone
    reject(bad,32);
    bad = prior;
    bad[13] |= 0x100;
    reject(bad,32);
    for (unsigned reg : {32u,39u,106u}) {
        bad = prior;
        bad[12] = 0x7e040200+reg;
        reject(bad,48);
    }
}
