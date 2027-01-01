#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static PixelStage translate(const Code& code) {
    return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("nested pair control at " + std::to_string(at.line()));
}

int main() {
    // Two independent interpolants. Keep v2 on the outer bypass, select
    // the high word of one of two pairs otherwise.
    Code code{0xbefc0304,0xc8100000,0xc8110001,0xc8140100,0xc8150101,0x7e040280,
              0x7c040880,0x7c020af9,0x06868880,0xbe86246a,0xbf880016};
    auto arm = [&](unsigned start, unsigned offset) {
        code.insert(code.end(),{start,0xbf880008,0x7e060281,0xf4241a80,0xfa000000|offset,
                                0xbf8cc07f,0x7e04026b,0x7e0c026a,0x7e0e0281,0x7e100282});
    };
    arm(0xbe882408,4);
    arm(0x8afe7e08,12);
    code.insert(code.end(),{0xbefe0408,0x7e060283,0xbefe0406,0xf4201a80,0xfa000014,
                            0xbf8cc07f,0xf800180f,0x02020202,0xbf810000});
    auto stage = translate(code);
    const auto& source = stage.source;
    check(source.contains("const device uint* nested136 = b0;"));
    check(source.contains("p56_0 = ((p24) && (p28)) ? nested136[1] : 0u;"));
    check(source.contains("p56_1 = ((p24) && (p28)) ? nested136[2] : 0u;"));
    check(source.contains("p96_0 = ((p24) && (!p28)) ? nested136[3] : 0u;"));
    check(source.contains("p96_1 = ((p24) && (!p28)) ? nested136[4] : 0u;"));
    check(source.contains("join124_2_84 = !p28 ? r108 : r68;"));
    check(source.contains("join132_2 = p24 ? join124_2_84 : r20;"));
    check(stage.reads.size() == 1 && stage.reads.front().offset == 20 &&
          stage.reads.front().bytes == 4 && stage.reads.front().prefix());

    // The unconditional dword alone owns the entire 24-byte prefix.
    std::array<uint32_t,4> users{0x1000,16u<<16,2,0x4dfac};
    uint8_t data[24]{};
    auto bind_bytes = [&](unsigned count) {
        const ps5::gpu::Snapshot memory[]{{0x1000,{data,count}}};
        return archive_graphics::bind(stage.reads,users,memory);
    };
    auto buffers = bind_bytes(24);
    check(buffers.size() == 1 && buffers.front().data.size() == 24);
    auto fails = [&](unsigned count, std::string_view reason) {
        try { bind_bytes(count); }
        catch (const ps5::gpu::Error& e) { check(e.reason == reason); return; }
        check(false);
    };
    fails(23,"missing_range");
    users[2] = 1;
    fails(24,"buffer_bounds");

    // Constant masks exercise the translator's actual EXECZ skips. A
    // skipped arm can point beyond the mandatory prefix without extending it.
    auto bypass = code;
    bypass[9] = 0xbe862480;
    bypass[15] = bypass[25] = 0xfa000080;
    const auto off = translate(bypass);
    check(off.reads.size() == 1 && !off.source.contains("nested"));
    for (bool first : {false,true}) {
        auto single = code;
        single[11] = first ? 0xbe88247e : 0xbe882480;
        single[first ? 25 : 15] = 0xfa000080;
        const auto one = translate(single);
        check(one.reads.size() == 1 && one.source.contains("nested136[2]") == first &&
              one.source.contains("nested136[4]") != first);
    }

    auto reject = [&](unsigned index, uint32_t word) {
        auto bad = code;
        bad[index] = word;
        try { (void)translate(bad); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid word " + std::to_string(index));
    };
    reject(10,0xbf880015); // outer bypass misses restore
    reject(12,0xbf880007); // inner bypass enters the first arm
    reject(21,0x8afe7e06); // complement uses outer save
    reject(22,0xbf880007);
    reject(31,0xbefe0406);
    reject(33,0xbefe0408);
    reject(16,0xbf8cc17f); // LGKM still pending
    reject(26,0xbf8cc17f);
    reject(17,0x7e04026a); // wrong VCC half
    reject(32,0x7e06026b); // stale after inner join
    reject(34,0xf4201a81); // different descriptor
    reject(35,0xfa00000c); // short prefix
    reject(15,0xfa000014); // first pair straddles the end
    reject(25,0xfa000014);
    reject(15,0xfa000005); // unaligned
    reject(25,0x0000000c); // dynamic offset
    reject(32,0xbe800380); // clobber descriptor before mandatory load
}
