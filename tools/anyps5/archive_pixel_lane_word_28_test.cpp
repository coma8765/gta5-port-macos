#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::logic_error("scalar lane control at line " + std::to_string(at.line()));
}

static PixelStage translate(const Code& code, unsigned width, bool stale = false) {
    constexpr uint64_t entry = 0x1000;
    std::map<unsigned,uint32_t> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},
        {0x2c08,entry>>8},{0x2c09,0}};
    regs[0xa1b6] = width == 32 ? 0x8000 : 0;
    auto get = [&](unsigned n) -> std::optional<uint32_t> {
        if (regs.contains(n)) return regs.at(n);
        return {};
    };
    auto request = draw_pixel_request(get,{});
    const auto program = RdnaInstructionDecoder{}.Decode(code);
    auto bytes = code;
    if (stale) bytes[8] ^= 512;
    const ps5::gpu::Snapshot allocation[]{{entry,
        {reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size()*sizeof(uint32_t)}}};
    if (!width) regs.erase(0xa1b6);
    request.resources(get,allocation);
    request.base = entry;
    check(pixel_lane_width(request,program) == (stale ? 0 : width));
    return pixel_msl(program,request);
}

int main() {
    constexpr uint32_t wait = 0xbf8cc07f, nop = 0xbf800000;
    // Fetch a descriptor into s36:39, then a word into s32. Save it in
    // v8[34], clear s32 and store zero in v8[2]. Both keys must survive.
    const Code good{
        nop,0xf4080900,0xfa000010,wait,
        0xf4200812,0xfa00001c,wait,
        0xd7610008,0x14420,
        0xbea00380,0xd7610008,0x10420,
        0xd7600021,0x14508,0x7e000221,
        0xd7600022,0x10508,0x7e020222,
        0xf800180f,0x01000100,0xbf810000};
    const auto stage = translate(good,64);
    check(stage.source.contains("r56 = b1[0];") && stage.source.contains("r68 = 0u;") &&
          stage.source.contains("uint4(r56, r68, r56, r68)"));
    check(stage.reads.size() == 2);
    const auto& descriptor = stage.reads[0];
    const auto& word = stage.reads[1];
    check(descriptor.raw && descriptor.sgpr == 0 && descriptor.parent == -1 &&
          descriptor.offset == 16 && descriptor.bytes == 16);
    check(!word.raw && word.parent == 0 && !word.parent_word && !word.prefix() &&
          word.offset == 28 && word.bytes == 4);

    auto reject = [&](const Code& code, unsigned width, unsigned pc, bool stale = false,
                      std::source_location at = std::source_location::current()) {
        try { (void)translate(code,width,stale); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what()).contains("at byte " + std::to_string(pc)),at);
            if (width != 64 || stale)
                check(std::string_view(error.what()) == "pixel lane requires wave size at byte 28",at);
            return;
        }
        check(false,at);
    };
    reject(good,0,28);
    reject(good,32,28);
    reject(good,64,28,true);
    auto low = good;
    low[8] = 0x10620; // lane 3
    low[13] = 0x10708;
    for (unsigned width : {0u,32u,64u}) check(translate(low,width).source == stage.source);

    auto bad = [&](unsigned index, uint32_t value, unsigned pc,
                   std::source_location at = std::source_location::current()) {
        auto code = good;
        code[index] = value;
        reject(code,64,pc,false,at);
    };
    for (auto index : {3u,6u}) {
        const unsigned consumer = index == 3 ? 16 : 28;
        bad(index,nop,consumer);
        bad(index,0xbf8c3f70,consumer); // VM only
        bad(index,wait | 0x100,consumer); // lgkmcnt(1)
    }
    bad(8,0x14421,28); // undefined scalar
    bad(13,0x14308,48); // untouched lane
    bad(13,0x14509,48); // different VGPR
    bad(9,0x7e100280,40); // full write over the spill
    bad(14,0x7e000308,56); // mixed v8 as a whole vector

    auto replaced = good;
    replaced[11] = 0x14420; // overwrite the exact key with zero
    replaced[16] = 0x14508;
    check(translate(replaced,64).source.contains("r56 = 0u;"));

    auto branch = good;
    branch.insert(branch.begin()+18,{0xbf098321,0xbf840001,0x7e020281});
    const auto joined = translate(branch,64);
    check(joined.source.contains("p72 = b1[0] >= 3u;") &&
          joined.source.contains("join84_1 = p72 ? r80 : r68;"));
    branch.insert(branch.begin()+21,{0xd7600021,0x14508,0x7e000221});
    const auto after = translate(branch,64);
    check(after.source.contains("r92 = b1[0];") &&
          after.source.contains("uint4(r92, join84_1, r92, join84_1)"));
    // A conditional overwrite cannot establish a single reaching value.
    branch.erase(branch.begin()+20);
    branch[19] = 0xbf840002;
    branch.insert(branch.begin()+20,{0xd7610008,0x14420});
    reject(branch,64,80);

    // Supply exactly the two addressed intervals, with no prefix bytes.
    using namespace ps5::gpu;
    const std::array<Word,2> users{0x2000,0};
    std::array<Word,4> view{0x3000,16u<<16,2,0x4dfac};
    std::array<uint8_t,4> data{2,0,0,0};
    auto bind_word = [&](size_t descriptor_bytes, size_t data_bytes) {
        const Snapshot memory[]{
            {0x2010,{reinterpret_cast<const uint8_t*>(view.data()),descriptor_bytes}},
            {0x301c,std::span(data).first(data_bytes)}};
        return archive_graphics::bind(stage.reads,users,memory);
    };
    for (uint8_t value : {2,3}) {
        data[0] = value;
        const auto buffers = bind_word(16,4);
        check(buffers.size() == 2 && buffers[0].data.size() == 16 &&
              buffers[1].data.size() == 4 && buffers[1].data[0] == value);
    }
    auto missing = [&](size_t descriptor_bytes, size_t data_bytes, std::string_view reason) {
        try { (void)bind_word(descriptor_bytes,data_bytes); }
        catch (const Error& error) { check(error.reason == reason); return; }
        check(false);
    };
    missing(15,4,"missing_range");
    missing(16,3,"missing_range");
    view[2] = 1;
    missing(16,4,"buffer_bounds");
}
