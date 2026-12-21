#include "gpu/shader/rdna.hpp"
#include "gpu/shader/procedural_msl.hpp"
#include "gpu/shader/color_program_msl.hpp"
#include "procedural_fixture.hpp"
#include "color_fixture.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

// gfx1030 ISA examples. Compare llvm/test/MC/AMDGPU/gfx10_asm_{mubuf,
// sop,vop1,vop2}.s. No private shader binaries are required.
constexpr std::array<Word, 8> kernel{
    0xe0302000, 0x80000100, // buffer_load_dword v1, v0, s[0:3], 0 idxen
    0xbf8c3f70,             // s_waitcnt vmcnt(0)
    0x3a0202ff, 0xffffffff, // v_xor_b32_e32 v1, literal, v1
    0xe0702000, 0x80010100, // buffer_store_dword v1, v0, s[4:7], 0 idxen
    0xbf810000              // s_endpgm
};

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

static void rejects(std::span<const Word> code, std::size_t offset, std::string_view reason) {
    try {
        decode_rdna(code);
    } catch (const Error& e) {
        require(e.stage && std::string_view(e.stage) == "compute", "incorrect stage");
        require(e.reason == reason && e.offset == offset, "incorrect diagnostic");
        require(offset < code.size() ? e.operation == code[offset] : !e.operation,
                "incorrect faulting word");
        return;
    }
    throw std::runtime_error("accepted invalid shader");
}

static void rounding() {
    // llvm-mc -triple=amdgcn -mcpu=gfx1010 -show-encoding
    auto uv = procedural_fixture;
    uv[23] = 0x7e18430c; // v_trunc_f32_e32 v12, v12
    const auto p = decode_procedural(uv);
    p.validate_inputs({2,4,-0.5f},{1,1});
    require(emit_procedural(p).find(" = trunc(r") != std::string::npos, "missing trunc");

    auto color = color_fixture;
    color[42] = 0x7e204710; // v_rndne_f32_e32 v16, v16
    const auto c = decode_color_program(color);
    c.validate_inputs({2,4,-0.5f},{1,1,1,1},{1,1});
    require(emit_color_program(c).find(" = rint(r") != std::string::npos, "missing rint");

    for (Word invalid : {0x7e1842f9u, 0x7e184b0cu}) { // SDWA or adjacent opcode
        uv[23] = invalid;
        try {
            decode_procedural(uv);
        } catch (const Error& error) {
            require(error.offset == 23 && std::string_view(error.reason) == "unsupported_procedural_unary",
                    "wrong VOP1 diagnostic");
            continue;
        }
        throw std::runtime_error("unsupported VOP1 form accepted");
    }
}

int main() try {
    rounding();
    auto code = kernel;
    const auto program = decode_rdna(code);
    code.fill(0);
    const auto source = emit_rdna(program);
    require(source.find("v1 = 4294967295u ^ v1;") != std::string::npos, "missing XOR literal");
    const auto ops = program.instructions();
    require(ops.size() == 5 && ops[0].op == RdnaOp::load && ops[0].reg == 1 &&
            ops[1].op == RdnaOp::wait && ops[1].offset == 2 &&
            ops[2].op == RdnaOp::bit_xor && ops[2].offset == 3 &&
            ops[2].literal == 0xffffffff && ops[2].rhs == 1 &&
            ops[3].op == RdnaOp::store && ops[3].offset == 5 &&
            ops[4].op == RdnaOp::end && ops[4].offset == 7, "wrong instruction boundaries");

    // llvm-mc-19 -triple=amdgcn -mcpu=gfx1030 -show-encoding
    Word masked[]{
        0xe0302000, 0x80000100, 0xbf8c3f70,
        0x7e0402ff, 0xff00ff00, // v_mov_b32_e32 v2, 0xff00ff00
        0x36060302,             // v_and_b32_e32 v3, v2, v1
        0x380606ff, 0xabcdef01, // v_or_b32_e32 v3, 0xabcdef01, v3
        0x3a060103,             // v_xor_b32_e32 v3, v3, v0
        0xe0702000, 0x80010300, 0xbf810000, 0xbf9f0000
    };
    const auto result = emit_rdna(decode_rdna(masked));
    require(result.find(R"(    uint v1 = src[v0];
    uint v2 = 4278255360u;
    uint v3 = v2 & v1;
    v3 = 2882400001u | v3;
    v3 = v3 ^ v0;
    dst[v0] = v3;
)") != std::string::npos, "incorrect register data flow");
    rejects(std::span(masked).first(4), 3, "truncated_shader");
    constexpr std::size_t offsets[]{0, 0, 2, 3, 3, 5, 5, 7};
    for (std::size_t i = 0; i < kernel.size(); ++i)
        rejects(std::span(kernel).first(i), offsets[i], "truncated_shader");

    auto bad = [&](std::size_t i, Word word, std::size_t pc, std::string_view reason) {
        auto copy = kernel;
        copy[i] = word;
        rejects(copy, pc, reason);
    };
    bad(0, 0xe0306000, 0, "rdna_buffer_order"); // glc
    bad(1, 0x80000000, 0, "rdna_index_write");
    bad(1, 0x80000101, 0, "unsupported_rdna_binding");
    bad(1, 0x80400100, 0, "unsupported_rdna_binding"); // slc
    bad(2, 0xbf8c3f71, 2, "missing_rdna_wait");
    bad(2, 0xe0702000, 2, "rdna_buffer_order");
    bad(3, 0xbf820000, 3, "unsupported_rdna_opcode"); // s_branch into literal
    bad(3, 0xe0302000, 3, "unsupported_rdna_opcode"); // second load
    bad(3, 0x3a0202fe, 3, "unsupported_rdna_operand");
    bad(3, 0x3a0002ff, 3, "rdna_index_write");
    bad(3, 0x3a0204ff, 3, "uninitialized_vgpr");
    bad(3, 0x3a020302, 3, "uninitialized_vgpr");
    bad(5, 0xe0702001, 5, "unsupported_rdna_opcode"); // nonzero offset
    bad(6, 0x80000100, 5, "unsupported_rdna_binding");
    bad(6, 0x80010200, 5, "uninitialized_vgpr");
    bad(7, 0xe0702000, 7, "rdna_buffer_order"); // second store

    std::vector<Word> padded(kernel.begin(), kernel.end());
    padded.resize(256, 0xbf800000);
    require(emit_rdna(decode_rdna(padded)) == source, "padding changed kernel");
    padded.back() = 0xbf820000;
    rejects(padded, 255, "rdna_trailing_code");
    padded.push_back(0);
    rejects(padded, 256, "rdna_word_limit");
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
