#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ShaderRecompiler;

int main() {
    using Code = std::vector<uint32_t>;
    constexpr uint64_t entry = 0x1000;
    std::map<unsigned,uint32_t> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},
        {0x2c08,entry>>8},{0x2c09,0}};
    auto get = [&](unsigned n) -> std::optional<uint32_t> {
        if (regs.contains(n)) return regs.at(n);
        return {};
    };
    auto check = [](bool ok, std::source_location at = std::source_location::current()) {
        if (!ok) throw std::runtime_error("WQM spill control failed at line " + std::to_string(at.line()));
    };
    // Preserve s4:5 across WQM. Store high then low into v8 lanes 1,0.
    // Reload low then high to s2:3 and restore expanded then original EXEC.
    const Code good{
        0xbe84047e,0xbefe0a7e,
        0xd7610008,0x1027f,0xd7610008,0x1007e,
        0x7e000280,
        0xd7600002,0x10108,0xd7600003,0x10308,
        0xbf800000,0xbefe0402,0xbefe0404,0xf800180f,0,0xbf810000};
    auto translate = [&](Code code, unsigned width, bool stale = false) {
        regs[0xa1b6] = width == 32 ? 0x8000 : 0;
        RdnaProgram program;
        try { program = RdnaInstructionDecoder{}.Decode(code); }
        catch (const std::invalid_argument&) { return std::string{}; } // unsupported modifiers
        const ps5::gpu::Snapshot allocation[]{{entry,
            {reinterpret_cast<const uint8_t*>(code.data()),code.size()*sizeof(uint32_t)}}};
        auto request = draw_pixel_request(get,{});
        if (!width) regs.erase(0xa1b6);
        request.resources(get,allocation);
        request.base = entry;
        if (stale) code[3] ^= 512;
        check(pixel_lane_width(request,program) == (stale ? 0 : width));
        try { return pixel_msl(program,request).source; }
        catch (const std::runtime_error&) { return std::string{}; }
    };
    const auto source = translate(good,64);
    check(!source.empty());
    check(translate(good,64,true).empty());
    for (unsigned width : {0u,32u,64u}) {
        // Removing a redundant snapshot must produce the same shader,
        // including when there is no proof of the hardware width.
        auto control = good;
        std::fill(control.begin()+2,control.begin()+6,0xbf800000);
        std::fill(control.begin()+7,control.begin()+13,0xbf800000);
        check(translate(control,width) == source);
        check(translate(good,width).empty() == (width != 64));
        auto reject = [&](size_t index, uint32_t word,
                          std::source_location at = std::source_location::current()) {
            auto code = good;
            code[index] = word;
            check(translate(code,width).empty(),at);
        };
        reject(3,0x1027e); // low first
        reject(5,0x1007f); // duplicate high
        reject(5,0x1027e); // same lane
        reject(4,0xd7610009);
        reject(2,0xd7610108); // ABS
        reject(5,0x2001007e); // NEG
        reject(6,0x7e100280); // overwrite v8
        reject(6,0xbf820000); // branch
        reject(8,0x10308); // high first
        reject(10,0x10508); // unrelated lane
        reject(10,0x10309); // unrelated VGPR
        reject(9,0xd7600005); // unrelated SGPR
        reject(9,0xd7600103); // modified reload
        reject(11,0xbe820380); // low clobber
        reject(11,0xbe830380); // high clobber
        reject(11,0xbe850380); // outer high clobber
        reject(11,0x7e000203); // opaque high as scalar
        reject(12,0xbefe0404); // outer first
        reject(13,0xbf800000); // missing outer restore
        auto code = good;
        code.erase(code.begin()+4,code.begin()+6); // missing low store
        check(translate(code,width).empty());
        code = good;
        code.erase(code.begin()+9,code.begin()+11);
        check(translate(code,width).empty());
        code = good;
        code.insert(code.begin()+7,{0xd7610008,0x10280});
        check(translate(code,width).empty());
    }
    auto wide = good;
    wide[3] += 32 << 9;
    wide[10] += 32 << 9;
    check(translate(wide,64) == source);
    auto nested = good;
    nested.insert(nested.begin()+2,0xbe86047e);
    nested.insert(nested.begin()+8,0xbefe0406);
    check(!translate(nested,64).empty());
    nested.insert(nested.begin()+7,0xbf880001); // nonempty EXECZ to local restore
    check(!translate(nested,64).empty());
    nested[7] = 0xbf880002; // bypass the restore
    check(translate(nested,64).empty());

    // Both snapshots occupy v8. Evict the outer s4:5 with a complete
    // scalar load, then reconstruct it in s6:7 after the expanded restore.
    Code both{
        0xbe84047e,0xbefe0a7e,
        0xd7610008,0x10405,0xd7610008,0x10604,
        0xd7610008,0x1027f,0xd7610008,0x1007e,
        0xf4280100,0xfa000000,0xbf8cc07f,0x7e000280,
        0xd7600002,0x10108,0xd7600003,0x10308,0xbefe0402,
        0xd7600007,0x10508,0xd7600006,0x10708,0xbefe0406,
        0xf800180f,0,0xbf810000};
    check(!translate(both,64).empty());
    both[7] = 0x1047f; // collision with outer high
    check(translate(both,64).empty());
    both[7] = 0x1027f;
    both[17] = 0x10508; // outer high cannot complete expanded pair
    check(translate(both,64).empty());
}
