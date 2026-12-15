#include "alpha_fixture.hpp"
#include "gpu/shader/alpha_composite_msl.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr auto entry = std::to_array(batch_shaders::alpha_composite);
static_assert(entry.size() == alpha_composite_words);

void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected alpha composite program");
}

void reject(std::span<const Word> code, std::size_t offset) {
    try {
        decode_alpha_composite(code);
    } catch (const Error& e) {
        if (!e.stage || std::string_view(e.stage) != "fragment" || e.offset != offset) throw;
        if (offset < code.size()) check(e.operation == code[offset]);
        else check(!e.operation);
        return;
    }
    throw std::runtime_error("invalid alpha composite accepted");
}
}

int main() try {
    const auto program = decode_alpha_composite(entry);
    check(program.vgpr_count() == 6 && program.m0_sgpr() == 28 && program.sampler_sgpr() == 24);
    check(program.uv()[0].channel == 0 && program.uv()[1].channel == 1);
    const auto samples = program.samples();
    check(samples[0].resource_sgpr == 16 && samples[1].resource_sgpr == 0 &&
          samples[2].resource_sgpr == 8);
    const auto output = program.rgba();
    check(!output[0].sample && output[1].sample && output[2].sample && output[3].sample);
    check(output[1].sample->offset == 12 && output[2].sample->offset == 10 &&
          output[3].sample->offset == 8);
    check(output[0].pack_offset == 17 && output[3].pack_offset == 15);

    // Use v[8:9] as UV, v7,v3,v1 for return values and v6,v2 for BA,RG.
    auto moved = entry;
    for (size_t i = 4; i < 8; ++i) moved[i] += 4 << 18;
    moved[9] = 0x00c40708;
    moved[11] = 0x00c00308;
    moved[13] = 0x00c20108;
    moved[15] = 0x5e0c0f03;
    moved[17] = 0x5e0402f2;
    moved[20] = 0x0602;
    const auto remapped = decode_alpha_composite(moved);
    check(remapped.vgpr_count() == 10 && emit_alpha_composite(remapped) == emit_alpha_composite(program));

    // v[254:255] fits exactly. The caller must check the declared VGPR
    // budget against the resulting count before accepting a pipeline.
    for (size_t i = 4; i < 8; ++i) moved[i] += (254u - 8u) << 18;
    for (size_t i : {9,11,13}) moved[i] += 254u - 8u;
    check(decode_alpha_composite(moved).vgpr_count() == 256);

    for (std::size_t i = 0; i < entry.size(); ++i) reject(std::span(entry).first(i), i);
    std::vector<Word> extra(entry.begin(), entry.end());
    extra.push_back(0xbf810000);
    reject(extra, entry.size());
    auto bad = [](size_t pc, Word word) {
        auto changed = entry;
        changed[pc] = word;
        reject(changed, pc);
    };
    for (size_t pc : {0,1,2,3,4,5,6,7,8,10,12,14,15,16,17,18,19,20,21})
        bad(pc, entry[pc] ^ 0x80000000);
    bad(4, 0xc8000000); // v0 needed by the other P1
    bad(5, 0xc8040100); // v1 needed by both P2s
    bad(5, 0xc8100100); // overwrite partial X
    bad(6, 0xc8150001); // P2 reads partial Y
    for (size_t pc : {9,11,13}) {
        bad(pc, entry[pc] ^ 1);          // different UV pair
        bad(pc, entry[pc] ^ (1u << 16)); // wrong image
        bad(pc, entry[pc] ^ (1u << 21)); // different sampler
        bad(pc, entry[pc] ^ (1u << 31)); // reserved operand
        bad(pc, entry[pc] | 255);        // VGPR pair overflow
    }
    bad(9, 0x00c40404);  // sample overwrites a live coordinate
    bad(11, 0x00c00004); // outstanding sample destination
    bad(13, 0x00c20104); // clobbers second sample
    bad(14, entry[16]);  // wrong first wait
    bad(15, 0x5e000104); // source still pending
    bad(15, 0x5e080101); // destination still pending
    bad(15, 0x5e000300); // reverse BA
    bad(16, entry[14]);
    bad(17, 0x5e0008f2); // clobbers BA
    bad(17, 0x5e0208f0); // wrong constant
    bad(20, 0x0100);     // reversed exported pairs
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
