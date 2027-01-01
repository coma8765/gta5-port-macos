#pragma once
#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <map>

namespace archive_graphics {
inline void check_pixel_export_binding() {
    using Registers = std::map<unsigned,unsigned>;
    // MRT0 maps to physical slot 2. Both compressed sources use v1 = 0.
    const uint32_t words[]{0x7e020280,0xf8001c0f,0x101,0xbf810000};
    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words);
    const Registers half{
        {0xa1c5,4},{0xa08f,0xf00},{0xa08e,0xf00},{0xa33a,(12u<<2) | (7u<<8)},
        {0xa336,1},{0xa392,0},{0xa3b2,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0},
        {0x2c08,16},{0x2c09,0}};
    auto regs = half;
    auto get = [&](unsigned reg) -> std::optional<unsigned> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    };
    auto fresh = [&] {
        auto request = draw_pixel_request(get,{});
        request.resources(get,{});
        return request;
    };
    const auto original = fresh();
    auto check = [&](unsigned mode, std::string_view unpack) {
        const auto stage = pixel_msl(program,fresh());
        if (stage.formats != mode || stage.write_mask != 0xf00 ||
            !stage.source.contains("color2 [[color(2)]]") || !stage.source.contains(unpack))
            throw std::runtime_error("wrong rebound pixel export");
    };
    auto stale = [&] {
        auto copy = original;
        try { copy.resources(get,{}); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "stale pixel destination state") return;
            throw;
        }
        throw std::runtime_error("accepted stale pixel destination state");
    };
    check(4,"as_type<half2>");
    regs[0xa1c5] = 5;
    regs[0xa33a] = 12u<<2;
    check(5,"as_type<ushort2>");
    stale();
    // Change only one register at a time, including an otherwise valid
    // relocation and a change to the active physical mask nibble.
    const Registers changed{{0xa1c5,5},{0xa08f,0x700},{0xa08e,0x700},{0xa33a,12u<<2},
                            {0xa336,2},{0xa392,1},{0xa3b2,1}};
    for (auto [reg,value] : changed) {
        regs = half;
        regs.at(reg) = value;
        stale();
        regs.erase(reg);
        stale();
    }
    regs = half;
    regs[0xa31c] = 0; // unrelated physical slot
    auto same = original;
    same.resources(get,{});
    if (pixel_msl(program,same).write_mask != 0xf00)
        throw std::runtime_error("lost unchanged pixel destination");
}
}
