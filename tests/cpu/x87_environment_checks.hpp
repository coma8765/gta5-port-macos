#pragma once
#include "x87_environment.hpp"
#include <stdexcept>

// Known layouts are independent of the decoder width and the save helpers.
inline void check_x87_environment() {
    using X87State = ps5::cpu::x87::State;
    X87State s;
    s.sw = 0x7508; // TOP=6, condition codes and a masked overflow.
    s.cw = 0x0b7e;
    s.tags = 0x4bfe;
    s.regs[6] = {0x8000000000000001ULL, 0x3fff};
    s.regs[7] = {0, 0x8000};
    s.regs[0] = {0x8000000000000000ULL, 0x7fff};
    s.regs[1] = {0x9876543210abcdefULL, 0x4001}; // Empty with retained data.
    s.regs[5] = {1, 0};
    s.ip = 0x12345678;
    s.dp = 0x89abcdef;
    s.cs = 0x315;
    s.ds = 0x2b;
    s.fop = 0x5ad;
    const auto original = s;
    alignas(16) std::array<uint8_t,512> area;
    std::array<uint8_t,256> xmm;
    for (unsigned i = 0; i < xmm.size(); ++i) xmm[i] = uint8_t(i ^ 0x59);
    const auto vectors = xmm;
    uint32_t mxcsr = 0xdfc1;
    uint64_t rax = 0x123456789abcdef0ULL;
    auto run = [&](uint8_t op, uint8_t modrm, bool writes = false, bool accepts = true) {
        bool store{};
        if (environment(s, op, modrm, area.data(), mxcsr, xmm.data(), rax, store) != accepts ||
            store != writes) throw std::runtime_error("x87 environment dispatch");
    };

    area.fill(0xa5);
    s.ip |= 0x1234ULL << 32;
    s.dp |= 0x5678ULL << 32;
    const auto before_save = s;
    run(0xae, 0x07, true); // FXSAVE
    constexpr uint8_t fx[]{
        0x7e,0x0b,0x08,0x75,0xe1,0,0xad,0x05, 0x78,0x56,0x34,0x12,0x15,0x03,0,0,
        0xef,0xcd,0xab,0x89,0x2b,0,0,0, 0xc1,0xdf,0,0,0xff,0xff,0,0,
        1,0,0,0,0,0,0,0x80,0xff,0x3f
    };
    if (s != before_save || std::memcmp(area.data(), fx, sizeof(fx)) ||
        area[57] != 0x80 || area[73] != 0x7f || area[80] != 0xef || area[144] != 1 ||
        std::memcmp(area.data()+160, vectors.data(), vectors.size()))
        throw std::runtime_error("FXSAVE physical tags or logical slots");
    for (unsigned i = 416; i < 512; ++i)
        if (area[i] != 0xa5) throw std::runtime_error("FXSAVE tail overwritten");

    s = {};
    xmm.fill(0);
    mxcsr = 0x1f80;
    area[26] = 1;
    run(0xae, 0x0f, false, false); // Reserved MXCSR bit must reject the entire restore.
    if (s != X87State{} || mxcsr != 0x1f80 || xmm != decltype(xmm){})
        throw std::runtime_error("partial FXRSTOR");
    area[26] = area[28] = area[29] = 0; // The saved mask is informational.
    run(0xae, 0x0f);
    if (s != original || xmm != vectors || mxcsr != 0xdfc1)
        throw std::runtime_error("FXRSTOR round trip");

    area.fill(0x5a);
    run(0xae, 0x1f, true); // STMXCSR and VSTMXCSR
    mxcsr = 0;
    run(0xae, 0x17); // LDMXCSR and VLDMXCSR
    area[3] = 0x80;
    run(0xae, 0x17, false, false);
    if (mxcsr != 0xdfc1 || area[4] != 0x5a) throw std::runtime_error("MXCSR width or validation");

    area.fill(0x5a);
    run(0xd9, 0x37, true); // FNSTENV
    constexpr uint8_t env[]{
        0x7e,0x0b,0,0,0x08,0x75,0,0,0xfe,0x4b,0,0,0x78,0x56,0x34,0x12,
        0x15,0x03,0xad,0x05,0xef,0xcd,0xab,0x89,0x2b,0,0,0
    };
    if (s.cw != 0x0b7f || std::memcmp(area.data(), env, sizeof(env)) || area[28] != 0x5a)
        throw std::runtime_error("FNSTENV layout or mask timing");
    s = {};
    s.regs = original.regs;
    area[8] &= 0xfc; // Force an inconsistent nonempty tag on the infinity.
    run(0xd9, 0x27); // FLDENV
    if (s != original) throw std::runtime_error("FLDENV tag reconstruction");

    area.fill(0xa5);
    run(0xd9, 0x3f, true); // FNSTCW
    if (area[0] != 0x7e || area[1] != 0x0b || area[2] != 0xa5)
        throw std::runtime_error("FNSTCW width");
    s.cw = 0x37f;
    s.sw |= 1;
    run(0x9b, 0); // WAIT with invalid masked
    run(0xd9, 0x2f); // FLDCW exposes a prior exception.
    run(0x9b, 0, false, false);
    run(0xdf, 0xe0);
    run(0xdd, 0x3f, true);
    if (rax != 0x123456789abcf589ULL || area[0] != 0x89 || area[1] != 0xf5 || area[2] != 0xa5)
        throw std::runtime_error("FNSTSW pending exception");
    run(0xd9, 0x37, true); // Nonwaiting save masks the pending exception.
    run(0x9b, 0);
    if (s.cw != 0x0b7f || s.sw != 0x7509) throw std::runtime_error("FNSTENV pending mask");
    run(0xd9, 0x27);
    run(0x9b, 0, false, false);
    run(0xdb, 0xe2); // FNCLEX
    run(0x9b, 0);
    run(0x77, 0); // EMMS
    if (s.tags != 0xffff || s.sw != 0x7500 || s.regs != original.regs || xmm != vectors || mxcsr != 0xdfc1)
        throw std::runtime_error("FNCLEX or EMMS state");
}
