#include "archive_vertex.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <iostream>
#include <vector>

namespace {
using Word = std::uint32_t;
using Code = std::vector<Word>;

// Generate an independent register allocation and issue order for the
// count extraction and position arithmetic.
Code fixture(Word temp, Word mask) {
    Code code;
    auto sop = [&](Word op, Word dst, Word x, Word y) {
        code.push_back(op | (dst << 16) | (y << 8) | x);
    };
    sop(0x87000000, temp, 3, 255); // vertices
    code.push_back(255);
    sop(0x93800000, temp+1, 3, 255); // primitives
    code.push_back((8u << 16) | 8u);
    sop(0x8f000000, temp+2, temp+1, 128+12);
    sop(0x88000000, 124, temp+2, temp);
    code.push_back(0xbf900000 | 9); // GS_ALLOC_REQ
    sop(0x81800000, temp+2, 128+64, temp+1);
    sop(0x90800000, 126, 193, temp+2);
    code.insert(code.end(), {0xf8000801u | (20u << 4), 0u});
    code.push_back(0xbf8cff0f);
    sop(0x81800000, temp+2, 128+64, temp);
    sop(0x90800000, 126, 193, temp+2);
    code.push_back(0x36000000 | (6u << 17) | (5u << 9) | (128+mask));
    code.push_back(0x2c000000 | (7u << 17) | (5u << 9) | (128+3));
    for (Word dst : {6u, 7u}) code.push_back(0x7e000c00 | (dst << 17) | (256+dst));
    code.push_back(0x7e000200 | (8u << 17) | 242); // 1.0
    code.push_back(0xd5410000 | 9);
    code.push_back(244u | (262u << 9) | (243u << 18));
    code.push_back(0xf800080f | (12u << 4));
    code.push_back(9u | (7u << 8) | (6u << 16) | (8u << 24));
    code.push_back(0xbf810000);
    return code;
}

std::string translate(const Code& code) {
    return archive_graphics::vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code)).source;
}

void reject(Code code, unsigned offset, Word change) {
    code.at(offset) ^= change;
    try {
        (void)translate(code);
    } catch (const std::invalid_argument&) { // decoder rejects some VOP3 modifiers
        return;
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("accepted malformed fixture at " + std::to_string(offset));
}
}

int main() try {
    auto code = fixture(9, 7);
    auto src = translate(code);
    if (src != translate(fixture(14, 7)) || src == translate(fixture(9, 3)) ||
        !src.contains("7u & id") || !src.contains("id >> (3u & 31u)") ||
        !src.contains("as_type<float>(1073741824u) * as_type<float>(r2)") ||
        !src.contains("float4(as_type<float>(r5), as_type<float>(r3), as_type<float>(r2), as_type<float>(r4))"))
        throw std::runtime_error("vertex routing mismatch");
    Code signed_code = code;
    signed_code.resize(16);
    signed_code.push_back(0xd7460000 | 9);
    signed_code.push_back(264u | (131u << 9) | (193u << 18)); // (instance << 3) - 1
    signed_code.push_back(0x7e000a00 | (9u << 17) | 265u);
    signed_code.push_back(0x7e000200 | (8u << 17) | 242u);
    signed_code.insert(signed_code.end(), code.end()-3, code.end());
    auto shifted = translate(signed_code);
    if (!shifted.contains("inst [[instance_id]]") ||
        !shifted.contains("(inst << (3u & 31u)) + 4294967295u") ||
        !shifted.contains("float(as_type<int>(r2))"))
        throw std::runtime_error("signed shift-add mismatch");
    reject(signed_code, 16, 1u << 8); // ABS
    reject(signed_code, 16, 1u << 11); // OP_SEL
    reject(signed_code, 17, 1u << 27); // OMOD
    reject(signed_code, 17, 1u << 29); // NEG
    reject(code, 1, 1); // count mask
    reject(code, 5, 1); // wrong m0 source
    reject(code, 6, 1); // wrong message
    reject(code, 10, 1); // altered connectivity
    reject(code, 11, 0x10); // outstanding exports
    reject(code, 12, 1u << 8); // wrong vertex count
    reject(code, 14, 1u << 9); // undefined input
    reject(code, 19, 1u << 15); // MAD clamp
    reject(code, 21, 1); // incomplete position
    reject(code, 22, 2); // undefined component
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
