#pragma once

// Fixed results complement the differential checks where both paths use
// compare_binary. Start with sticky precision and all arithmetic flags set.
void check_predicates() {
    auto run = [](const Op& op, Model& m, uint32_t raised, uint32_t flags = 0xad7) {
        m.scoped_ss = true;
        m.flags = 0xad7;
        m.mxcsr = 0x1fa0;
        op.run(m);
        if (!m.ok || m.mxcsr != (0x1fa0 | raised) || m.flags != flags)
            throw std::runtime_error(op.name);
    };
    auto comiss = [&](uint32_t a, uint32_t b, uint32_t flags, uint32_t raised = 0) {
        Model m;
        m.lo[0][0] = a;
        m.lo[2][0] = b;
        run(fp_op({0xc5,0xf8,0x2f,0xc2}), m, raised, 0x202 | flags);
        if (m.modified || m.lo[0][0] != a) throw std::runtime_error("VCOMISS modified XMM");
    };
    comiss(0, 0x80000000, 0x40);
    comiss(0xbf800000, 0, 1);
    comiss(1, 0, 0, 2);
    comiss(0, 0x7fc01234, 0x45, 1);
    comiss(0x7f801234, 0, 0x45, 1);

    auto scalar = [&](const Op& op, uint64_t a, uint64_t b, uint64_t expected, uint32_t raised) {
        Model m;
        m.hi[0][0] = m.hi[0][1] = UINT64_MAX;
        m.lo[1][0] = a;
        m.lo[1][1] = 0x12345678;
        m.lo[2][0] = b;
        run(op, m, raised);
        if (m.lo[0][0] != expected || m.lo[0][1] != m.lo[1][1] || m.hi[0][0] || m.hi[0][1])
            throw std::runtime_error(op.name);
    };
    const auto& eqss = fp_op({0xc5,0xf2,0xc2,0xc2,0x00});
    const auto& nless = fp_op({0xc5,0xf2,0xc2,0xc2,0x06});
    const auto& maxsd = fp_op({0xc5,0xf3,0x5f,0xc2});
    scalar(eqss, 0xfeedface80000000, 0, 0xfeedfaceffffffff, 0);
    scalar(eqss, 0, 0x7fc01234, 0, 0);
    scalar(eqss, 0, 0x7f801234, 0, 1);
    scalar(nless, 0x7fc01234, 0, UINT32_MAX, 1);
    scalar(maxsd, 0, 1ULL << 63, 1ULL << 63, 0);
    scalar(maxsd, 0x7ff8000000000001, 0, 0, 1);
    scalar(maxsd, 0, 0xfff0000000000001, 0xfff0000000000001, 1);

    // Compare zero with pairs (+1,-1), (-0,NaN), (-1,+1), (0,-0).
    Model m;
    m.lo[2][0] = 0xbf8000003f800000;
    m.lo[2][1] = 0x7fc0123480000000;
    m.hi[2][0] = 0x3f800000bf800000;
    m.hi[2][1] = 0x8000000000000000;
    run(fp_op({0xc5,0xf4,0xc2,0xc2,0x02}), m, 1);
    if (m.lo[0][0] != UINT32_MAX || m.lo[0][1] != UINT32_MAX ||
        m.hi[0][0] != 0xffffffff00000000 || m.hi[0][1] != UINT64_MAX)
        throw std::runtime_error("VCMPLEPS lane masks");
}
