#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ShaderRecompiler;

namespace {
using Code = std::vector<uint32_t>;
enum class Evidence { missing, narrow, wide, stale_entry, stale_bytes };

void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("lane ownership control failed at line " + std::to_string(at.line()));
}

std::string translate(const Code& code, Evidence evidence, unsigned rejected_at = 0, bool needs_width = false) {
    constexpr uint64_t entry = 0x1000;
    std::map<unsigned,uint32_t> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},
        {0x2c08,entry>>8},{0x2c09,0},{0xa1b6,evidence == Evidence::narrow ? 0x8000u : 0u}};
    auto get = [&](unsigned n) -> std::optional<uint32_t> {
        if (regs.contains(n)) return regs.at(n);
        return {};
    };
    const auto program = RdnaInstructionDecoder{}.Decode(code);
    auto registered = code;
    if (evidence == Evidence::stale_bytes) registered.front() ^= 1;
    const ps5::gpu::Snapshot memory[]{{entry,
        {reinterpret_cast<const uint8_t*>(registered.data()),registered.size()*sizeof(uint32_t)}}};
    auto request = draw_pixel_request(get,{});
    if (evidence == Evidence::missing) regs.erase(0xa1b6);
    request.resources(get,memory);
    request.width_only_entry = evidence == Evidence::stale_entry ? entry+256 : entry;
    const unsigned width = evidence == Evidence::wide ? 64 : evidence == Evidence::narrow ? 32 : 0;
    check(pixel_lane_width(request,program) == width);
    try {
        auto source = pixel_msl(program,request).source;
        check(!rejected_at);
        return source;
    } catch (const std::runtime_error& e) {
        if (!rejected_at) throw;
        const std::string error = e.what();
        const auto where = " at byte " + std::to_string(rejected_at);
        if (needs_width) check(error == "pixel lane requires wave size" + where);
        else check(error.starts_with("unsupported pixel operation" + where + " ("));
        return {};
    }
}

Code spill(unsigned lane, unsigned mask_high) {
    // Save coverage in v8, then recycle s12 and write the same lane of v9.
    // Reloading v8 must still produce 7, even if the low five bits of the
    // lane coincide with a word of the saved mask.
    return {
        0xbe84047e,0xbefe0a7e,
        0xd7610008,0x10005+(mask_high<<9),0xd7610008,0x10004+((mask_high-1)<<9),
        0xbe8c0387,0xd7610008,0x1000c+(lane<<9),
        0xbe8c0383,0xd7610009,0x1000c+(lane<<9),
        0xd7600006,0x10108+(lane<<9),0x7e000206,
        0xf4280100,0xfa000000,0xbf8cc07f, // evict s4:5 before recovering EXEC from v8
        0xd760000b,0x10108+(mask_high<<9),0xd760000a,0x10108+((mask_high-1)<<9),
        0xbefe040a,0xf800180f,0,0xbf810000};
}
}

int main() {
    using enum Evidence;
    Code literal(23,0xbf800000);
    literal[14] = 0x7e000287;
    literal[15] = 0xf4280100;
    literal[16] = 0xfa000000;
    literal[17] = 0xbf8cc07f;
    literal.insert(literal.end(),{0xf800180f,0,0xbf810000});
    const auto expected = translate(literal,missing);
    check(expected.find("fragment ") != std::string::npos);
    for (auto proof : {missing,narrow,wide,stale_entry,stale_bytes}) {
        for (auto [lane,high] : {std::pair{0u,5u},{31u,5u},{32u,1u},{63u,5u},
                                 {37u,5u},{41u,25u},{33u,1u}}) {
            const auto code = spill(lane,high);
            if (lane < 32 || proof == wide) check(translate(code,proof) == expected);
            else translate(code,proof,28,true);
        }
    }

    // Prove the read has its own width gate, even with only low stores.
    auto high_read = spill(31,5);
    high_read[13] = 0x10108+(63<<9);
    for (auto proof : {missing,narrow,stale_entry,stale_bytes}) translate(high_read,proof,48,true);
    translate(high_read,wide,48); // no owner for lane 63

    auto code = spill(37,5);
    code[13] = 0x10108+(36<<9); // adjacent lane was never written
    translate(code,wide,48);
    code[13] = 0x1010a+(37<<9); // same lane in an unrelated VGPR
    translate(code,wide,48);
    code = spill(37,5);
    code[9] = 0x7e100280; // full v8 write invalidates the spill
    translate(code,wide,48);
    translate(spill(5,5),wide,28); // cannot overwrite saved EXEC high
    translate(spill(4,5),wide,28); // or low
}
