#include "color_fixture.hpp"
#include "gpu/shader/color_program.hpp"

#include <iostream>
#include <source_location>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (ok) return;
    std::cerr << "test line " << where.line() << '\n';
    throw std::runtime_error("color graph mismatch");
}

void reject(auto work, std::string_view reason, size_t offset) {
    try {
        work();
    } catch (const Error& e) {
        if (e.reason == reason && e.offset == offset && e.stage &&
            std::string_view(e.stage) == "fragment") return;
        std::cerr << "wanted " << reason << " at " << offset << '\n';
        throw;
    }
    throw std::runtime_error("invalid color program accepted");
}

void bad(size_t pc, Word delta, std::string_view reason, size_t offset) {
    auto code = color_fixture;
    code.at(pc) ^= delta;
    reject([&]{ decode_color_program(code); },reason,offset);
}

void boundaries() {
    for (size_t i = 0; i < color_fixture.size(); ++i)
        reject([&]{ color_extent(std::span(color_fixture).first(i)); }, "truncated_shader", i);
    std::vector<Word> code(color_fixture.begin(), color_fixture.end());
    code[5] = 0xbf810000; // finite immediate, not a reachable END
    code.push_back(0xbf810000);
    check(color_extent(code) == color_fixture.size());
    reject([&]{ decode_color_program(code); }, "color_trailing_code", color_fixture.size());
    code.resize(max_color_words+1);
    reject([&]{ color_extent(code); }, "color_limit", max_color_words);
}

void hazards() {
    bad(0, 1, "unsupported_prefetch", 0);
    bad(1, 1, "invalid_color_m0", 1);
    bad(2, 1, "invalid_color_pair", 2);
    bad(5, 0x3e800000^0x7fc00000, "invalid_color_literal", 5);
    bad(6, 1<<16, "invalid_color_scratch", 6);
    bad(7, (32^12)<<16, "invalid_color_scratch", 7);
    bad(10, 4, "invalid_color_load", 10);
    bad(13, 1<<16, "invalid_color_save", 13);
    bad(14, 1, "missing_wqm", 14);
    bad(16, 256, "invalid_color_interpolation", 16);
    bad(17, 1, "missing_color_load_wait", 17);
    bad(18, (8^1)<<17, "color_clobber", 18); // overwrites P2 input
    bad(19, 256, "invalid_color_sdwa", 19);
    bad(21, 1, "invalid_color_interpolation", 21);
    bad(22, (0xA^6)<<17, "color_clobber", 22); // overwrites U
    bad(24, 1<<16, "invalid_color_image", 23);
    bad(25, (7^9)<<9, "invalid_color_source", 25); // sample still pending
    bad(25, (11^9)<<17, "color_clobber", 25);
    bad(31, 1, "invalid_color_compare", 31);
    bad(33, 128^31, "color_scalar_limit", 32);
    bad(35, 4, "invalid_color_phase", 35);
    bad(36, 1, "missing_color_load_wait", 36);
    bad(37, 1, "invalid_color_operand", 37); // no surviving VCC_HI
    bad(40, 1<<29, "invalid_color_mad", 39);
    bad(44, 32<<17, "color_vgpr_limit", 44);
    bad(48, 1<<29, "invalid_color_sdwa", 48);
    bad(53, 1<<23, "invalid_color_sdwa", 53);
    bad(54, 32^106, "invalid_color_operand", 54); // predicate replaced phase
    bad(56, (19^25)<<17, "invalid_color_source", 56);
    bad(57, (19^25)<<17, "invalid_color_source", 57); // FMAC reads old destination
    bad(62, 1<<13, "invalid_color_sdwa", 62);
    bad(67, (20^13)<<17, "invalid_color_source", 68); // RG overwrote blue
    bad(67, 8^19, "unbounded_color_export", 68);
    bad(68, 1, "invalid_color_pack", 68);
    bad(69, 1<<9, "invalid_color_alpha", 69);
    bad(70, 2, "missing_exec_restore", 70);
    bad(71, 1, "invalid_color_export", 71);
    bad(72, 1, "invalid_color_export", 72);
    bad(73, 1, "missing_color_end", 73);

    auto code = color_fixture;
    code[43] = code[42]; // phase load invalidated the first predicate
    reject([&]{ decode_color_program(code); }, "missing_color_compare", 44);
    code = color_fixture;
    code[37] ^= 106^32; // disconnect phase
    reject([&]{ decode_color_program(code); }, "missing_color_input", 34);
}

void inputs() {
    const auto p = decode_color_program(color_fixture);
    check(p.parameters().resource_sgpr == 16 && p.parameters().words == 2);
    check(p.phase().offset == 34 && p.phase().byte_offset == 0x570);
    check(p.color().offset == 9 && p.color().byte_offset == 0x4e0 && p.color().words == 4);
    check(p.sample_offset() == 23 && p.vgpr_count() == 22);
    Word next = 1;
    for (const auto& n : p.nodes()) {
        check(n.a < next && n.b < next && n.c < next);
        if (n.op == FloatOp::select)
            check(p.nodes()[n.a-1].op == (n.offset == 32 ? FloatOp::less : FloatOp::greater));
        if (n.op == FloatOp::fmac) check(n.offset == 57 && n.b == n.c);
        ++next;
    }
    check(std::ranges::count(p.nodes(), FloatOp::fmac, &FloatNode::op) == 1);
    for (auto id : p.rgb()) check(p.nodes()[id-1].op == FloatOp::saturate);
    p.validate_inputs({2,4,0.5f},{0.1f,1,-0.1f,1},{1,1});
    reject([&]{ p.validate_inputs({2,0,0},{},{1,1}); }, "invalid_color_scale", 2);
    reject([&]{ p.validate_inputs({2,4,NAN},{},{1,1}); }, "invalid_color_phase", 34);
    reject([&]{ p.validate_inputs({2,4,0},{0,0,0,INFINITY},{1,1}); }, "invalid_color_vector", 9);
    reject([&]{ p.validate_inputs({2,4,0},{},{17,1}); }, "invalid_color_uv", 23);
    reject([&]{ p.validate_inputs({0x1p120f,4,0},{},{2,1}); }, "color_range", 22);
}
}

int main() try {
    boundaries();
    hazards();
    inputs();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
