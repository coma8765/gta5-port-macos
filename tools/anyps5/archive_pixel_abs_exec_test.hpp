#pragma once

static void pixel_abs_exec() {
    // Interpolate v4, compare its magnitude to a literal in VCC_LO,
    // then use that same scalar inside the arm. Save entry EXEC in s[6:7].
    const std::vector<uint32_t> code{
        0xbefc0300,0xbeea03ff,0x3f000000,0xc8100000,0xc8110001,0xbe86047e,
        0x7c28d4f9,0x86260004,0xbf880003,0x7c08086a,0x8a866a06,0xbf840005,
        0xbefe0406,0x7e0a0280,0xf8001c0f,0x05050505,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    auto translate = [](const auto& words) {
        return pixel_msl(RdnaInstructionDecoder{}.Decode(words),4).source;
    };
    auto source = translate(code);
    check(source.contains("p24 = rdna_compare((as_type<uint>(in.attr0.x) & 0x7fffffffu), 1056964608u, 4u)") &&
          source.contains("p36 = rdna_compare(1056964608u, as_type<uint>(in.attr0.x), 4u)") &&
          source.contains("p40 = !(p24 && p36)") && source.contains("if (!p40) discard_fragment()"));
    // Ordered GT excludes equality (including signed zeros) and unordered
    // operands. A bypass must survive regardless of the inner comparison.
    for (uint32_t bits : {0x80000000u,0xffc00001u}) {
        auto words = code;
        words[2] = bits;
        source = translate(words);
        check(source.contains(" & 0x7fffffffu), " + std::to_string(bits) + "u, 4u)") &&
              source.contains("unordered ? 8u") && source.contains("p40 = !(p24 && p36)"));
    }
    // A write under narrowed EXEC must not leak into a bypassing lane.
    auto joined = code;
    joined[8]++;
    joined[14] = 0xf800180f; // full uncompressed export
    joined[15] = 0x04040404;
    joined.insert(joined.begin()+9,0x7e084904); // floor v4, v4
    source = pixel_msl(RdnaInstructionDecoder{}.Decode(joined),9).source;
    check(source.contains("join52_4 = p24 ? r36 : as_type<uint>(in.attr0.x)") &&
          source.contains("p44 = !(p24 && p40)"));
    auto invalid = [&](unsigned index, uint32_t word) {
        auto words = code;
        words[index] = word;
        reject(words,4);
    };
    invalid(1,0xbeeb03ff); // VCC_HI only
    invalid(4,0x7e080280); // unfinished interpolation
    invalid(5,0xbe860480); // no EXEC snapshot
    invalid(6,0x7c28d6f9); // wrong scalar
    invalid(7,0x86360004); // NEG as well as ABS
    invalid(7,0x86260005); // wrong VGPR
    invalid(7,0x86250004); // partial DWORD
    invalid(8,0xbf880002); // bypass misses restore
    invalid(9,0x7e080280); // stale VCC
    invalid(10,0x8a866a04); // filter another pair
    invalid(11,0xbf840004); // wrong empty exit
    invalid(12,0xbefe0404); // restore another pair
    auto words = code;
    words.insert(words.begin()+5,0xbeea0380); // replace reaching threshold
    reject(words,4);
    words = code;
    words.insert(words.begin()+5,{0xf4241a80,0xfa000000}); // pending VCC pair
    reject(words,4);
    words = code;
    words[8]++;
    words.insert(words.begin()+9,0xbefe0a7e); // introduce helpers inside the arm
    reject(words,4);
}
