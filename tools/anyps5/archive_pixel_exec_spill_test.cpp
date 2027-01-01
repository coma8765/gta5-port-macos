#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ShaderRecompiler;

int main() {
    using Code = std::vector<uint32_t>;
    constexpr uint64_t entry = 0x1000;
    std::map<unsigned,uint32_t> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0},
        {0x2c08,entry>>8},{0x2c09,0}};
    auto get = [&](unsigned n) -> std::optional<uint32_t> {
        if (regs.contains(n)) return regs.at(n);
        return {};
    };
    // Entry EXEC_HI and EXEC_LO separated by straight-line work. Reload
    // low then high into s0:1. Neither half is a scalar value.
    Code code{0xbfa00000,0xd7610008,0x1027f,0x7e000280};
    code.resize(33,0xbf800000);
    code.insert(code.end(),{0xd7610008,0x1007e,0xd7600000,0x10108,
                            0xd7600001,0x10308,0xbf800000,0xbefe0400,0xf800180f,0,0xbf810000});
    code.push_back(0); // allocation data after END
    const ps5::gpu::Snapshot memory[]{{entry,
        {reinterpret_cast<const uint8_t*>(code.data()),code.size()*sizeof(uint32_t)}}};
    auto bind_draw = [&] {
        auto draw = draw_pixel_request(get,{});
        draw.resources(get,memory);
        draw.base = entry;
        return draw;
    };
    auto check = [](bool ok, std::source_location at = std::source_location::current()) {
        if (!ok) throw std::runtime_error("spill control failed at line " + std::to_string(at.line()));
    };
    auto accepts = [](const PixelRequest& draw, const RdnaProgram& program) {
        try { (void)pixel_msl(program,draw); }
        catch (const std::runtime_error&) { return false; }
        return true;
    };
    const auto original = RdnaInstructionDecoder{}.Decode(code);
    check(accepts(bind_draw(),original));

    // Replace the low store in place between draws. The registration and
    // the decoder's non-owning code span now both see a second high store.
    code[34] = 0x1007f;
    const auto rebound = bind_draw();
    check(!accepts(rebound,RdnaInstructionDecoder{}.Decode(code)));
    check(!pixel_lane_width(rebound,original));
    check(!accepts(rebound,original));
    code[34] = 0x1007e;
    code.back() = 1;
    check(accepts(bind_draw(),original));

    // An unchanged pair cannot carry width across a different reaching
    // instruction. Even a valid replacement must be decoded again.
    code[3] = 0x7e000281;
    check(!accepts(bind_draw(),original));
    check(accepts(bind_draw(),RdnaInstructionDecoder{}.Decode(code)));
    code[3] = 0x7e000280;
    for (unsigned word : {0xbe800380u,0xbe810380u}) {
        code[39] = word; // clobber one reloaded SGPR before restoring EXEC
        check(!accepts(bind_draw(),RdnaInstructionDecoder{}.Decode(code)));
    }
    code[39] = 0xbf800000;
    check(accepts(bind_draw(),original));

    // Keep both halves of one wave64 VGPR live together. Evict the
    // original s4:7 and reload in reverse lane order, including the pairs
    // that would collide if a lane number were truncated to five bits.
    constexpr std::array lanes{0u,31u,32u,63u};
    Code mixed{0xf4280100,0xfa000000,0xbf8cc07f};
    for (unsigned n = 0; n < lanes.size(); ++n)
        mixed.insert(mixed.end(),{0xd7610008,0x10004u+n+(lanes[n]<<9)});
    mixed.insert(mixed.end(),{0xf4280100,0xfa000010,0xbf8cc07f});
    const auto first_read = mixed.size();
    for (unsigned n = 0; n < lanes.size(); ++n)
        mixed.insert(mixed.end(),{0xd7600004u+n,0x10108u+(lanes[3-n]<<9),0x7e000204u+n+(n<<17)});
    mixed.insert(mixed.end(),{0xf800180f,0x03020100,0xbf810000});
    const ps5::gpu::Snapshot allocation[]{{entry,
        {reinterpret_cast<const uint8_t*>(mixed.data()),mixed.size()*sizeof(uint32_t)}}};
    auto rebind = [&](PixelRequest request) {
        request.resources(get,allocation);
        request.base = entry;
        return request;
    };
    const auto wide = rebind(draw_pixel_request(get,{}));
    const auto program = RdnaInstructionDecoder{}.Decode(mixed);
    const auto source = pixel_msl(program,wide).source;
    check(source.contains("uint r64 = b0[3];") && source.contains("uint r76 = b0[2];") &&
          source.contains("uint r88 = b0[1];") && source.contains("uint r100 = b0[0];"));

    // A fresh wave32 registration cannot authorize either high lane. A
    // stale request must stay invalid even when the mode changes back.
    regs[0xa1b6] = 0x8000;
    const auto stale = rebind(wide);
    check(!stale.wave_size && !accepts(stale,program));
    check(!accepts(rebind(draw_pixel_request(get,{})),program));
    regs[0xa1b6] = 0;
    check(!accepts(rebind(stale),program));
    check(accepts(rebind(draw_pixel_request(get,{})),program));

    // Change just the high lane bit of the first reload. Both versions
    // are valid but the old decode cannot select the new registration.
    mixed[first_read+1] ^= 32u << 9;
    const auto changed = rebind(draw_pixel_request(get,{}));
    check(!accepts(changed,program));
    check(pixel_msl(RdnaInstructionDecoder{}.Decode(mixed),changed).source.contains("uint r64 = b0[1];"));
}
