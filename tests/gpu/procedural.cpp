#include "gpu/shader/procedural.hpp"
#include "procedural_fixture.hpp"

#include <iostream>
#include <source_location>
#include <string_view>

namespace {
using namespace ps5::gpu;
void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) {
        std::cerr << "check at line " << at.line() << '\n';
        throw std::runtime_error("procedural test failed");
    }
}

void reject(auto work, std::string_view why, size_t at) {
    try {
        work();
    } catch (const Error& e) {
        if (e.stage && std::string_view(e.stage) == "fragment" && why == e.reason && e.offset == at)
            return;
        throw;
    }
    throw std::runtime_error("invalid shader accepted");
}

void bad(Word pc, Word bits, std::string_view why, Word at) {
    auto code = procedural_fixture;
    code[pc] ^= bits;
    reject([&]{ decode_procedural(code); }, why, at);
}

void boundaries() {
    for (size_t size = 0; size < procedural_fixture.size(); ++size)
        reject([&]{ decode_procedural(std::span(procedural_fixture).first(size)); },
               "truncated_shader", size);
    std::vector<Word> code(procedural_fixture.begin(),procedural_fixture.end());
    code.push_back(0xbf810000);
    reject([&]{ decode_procedural(code); }, "procedural_trailing_code", procedural_fixture.size());
    code.resize(max_procedural_words+1);
    reject([&]{ decode_procedural(code); }, "procedural_limit", max_procedural_words);
}

void hazards() {
    bad(0, 1, "unsupported_prefetch", 0);
    bad(1, 1, "invalid_procedural_m0", 1);
    bad(2, 1, "invalid_procedural_pair", 2);
    bad(4, 1, "invalid_procedural_phase", 4);
    bad(5, 4, "invalid_procedural_phase", 5);
    bad(6, 2 << 16, "procedural_sgpr_alias", 6);
    bad(7, 1 << 16, "procedural_sgpr_alias", 7);
    bad(9, 4 << 16, "procedural_sgpr_alias", 9);
    bad(10, 1, "missing_wqm", 10);
    bad(11, 2 << 8, "invalid_procedural_interpolation", 11);
    bad(12, 1 << 8, "invalid_procedural_interpolation", 12);
    bad(13, 1, "missing_procedural_load_wait", 13);
    bad(14, (8^6) << 17, "procedural_interpolation_clobber", 14);
    bad(15, 8 << 17, "procedural_interpolation_clobber", 15);
    bad(16, 1 << 18, "invalid_procedural_interpolation", 16);
    bad(19, 0x41000000, "invalid_procedural_literal", 19); // infinity
    bad(22, 32 << 17, "procedural_vgpr_limit", 22);
    bad(26, 1 << 29, "invalid_procedural_modifiers", 26);
    bad(29, 1 << 8, "invalid_procedural_sdwa", 29);
    bad(37, 1 << 29, "invalid_procedural_sdwa", 37);
    bad(39, (11^28) << 17, "invalid_procedural_source", 39); // MAC reads old dst
    bad(44, 1 << 31, "invalid_procedural_sdwa", 44);
    bad(47, 0x10e^106, "invalid_procedural_operand", 47); // VCC now holds a mask
    bad(50, 1 << 21, "invalid_procedural_image", 49);
    bad(50, 20^6, "missing_procedural_input", 49);
    bad(51, 1, "missing_procedural_sample_wait", 51);
    bad(52, 1 << 17, "invalid_procedural_pack", 52); // clobber blue
    bad(54, 1 << 9, "invalid_procedural_alpha", 54);
    bad(55, 2, "missing_exec_restore", 55);
    bad(56, 1 << 11, "invalid_procedural_export", 56);
    bad(57, 1, "invalid_procedural_export", 57);
    bad(58, 1, "missing_procedural_end", 58);

    auto code = procedural_fixture;
    code[42] = code[22]; // replace compare with valid ADD
    reject([&]{ decode_procedural(code); }, "missing_procedural_compare", 43);
}

void inputs() {
    const auto p = decode_procedural(procedural_fixture);
    check(p.sample_offset() == 49 && p.vgpr_count() == 22);
    check(p.parameters().resource_sgpr == 16 && p.phase().byte_offset == 0x570);
    check(p.uv()[0] != p.uv()[1]);
    Word next = 1;
    for (const auto& n : p.nodes()) {
        check(n.a < next && n.b < next && n.c < next);
        if (n.op == ProceduralOp::select)
            check(p.nodes()[n.a-1].op == ProceduralOp::greater);
        ++next;
    }
    p.validate_inputs({2,4,-0.5f},{1,1});
    for (float x : {0.f,-1.f,INFINITY,NAN,0x1p-130f}) {
        reject([&]{ p.validate_inputs({x,4,0},{1,1}); }, "invalid_procedural_divisor", 2);
        reject([&]{ p.validate_inputs({2,x,0},{1,1}); }, "invalid_procedural_divisor", 2);
    }
    reject([&]{ p.validate_inputs({2,4,NAN},{1,1}); }, "invalid_procedural_phase", 4);
    reject([&]{ p.validate_inputs({2,4,1},{1,17}); }, "invalid_procedural_uv", 49);
    reject([&]{ p.validate_inputs({2,4,0x1p121f},{1,1}); }, "procedural_range", 4);
}
}

int main() try {
    boundaries();
    hazards();
    inputs();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
