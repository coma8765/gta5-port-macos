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

    auto packed = [&]<class V>(const Op& op, V a, V b, V expected, unsigned raised, unsigned indexed = 0) {
        Model m;
        auto put = [&](unsigned reg, const V& lanes) {
            std::memcpy(m.lo[reg], lanes.data(), 16);
            std::memcpy(m.hi[reg], lanes.data() + lanes.size() / 2, 16);
        };
        put(1, a);
        if (indexed) {
            // [rdi + r8*2 + 1] ends at the final readable byte.
            m.r[7] = data + m.bytes.size() - indexed - 5;
            m.r[8] = 2;
            std::memcpy(m.bytes.data() + m.bytes.size() - indexed, b.data(), indexed);
        } else put(2, b);
        m.hi[0][0] = m.hi[0][1] = UINT64_MAX;
        run(op, m, raised);
        if (m.modified != 1 || std::memcmp(m.lo[0], expected.data(), 16) ||
            std::memcmp(m.hi[0], expected.data() + expected.size() / 2, 16))
            throw std::runtime_error(op.name);
    };
    using PD = std::array<uint64_t, 4>;
    constexpr uint64_t negzero = 1ULL << 63, one = 0x3ff0000000000000, two = 0x4000000000000000;
    constexpr uint64_t qnan = 0x7ff8000000001234, snan = 0xfff0000000005678;
    const auto& maxpd = fp_op({0xc5,0xf5,0x5f,0xc2});
    // The second source wins signed-zero ties and unordered comparisons.
    const PD a{negzero, one, two, qnan}, b{0, one, one, two};
    packed(maxpd, a, b, PD{0, one, two, two}, 1);
    packed(maxpd, b, a, PD{negzero, one, two, qnan}, 1);
    packed(maxpd, PD{one, two, 0, one}, PD{snan, one, two, one}, PD{snan, two, two, one}, 1);
    packed(maxpd, PD{negzero, two, one, 0}, PD{0, one, two, negzero}, PD{0, two, two, negzero}, 0);

    using PS = std::array<uint32_t, 8>;
    constexpr uint32_t pos = 0x3f800000, neg = 0xbf800000, sign = 0x80000000, yes = UINT32_MAX;
    const PS x{0, pos, pos, 0x7fc01234, neg, 0x7f801234, 0, pos};
    const PS y{sign, pos, 0, pos, pos, pos, 0, pos};
    // Quiet equality raises invalid only for the signaling NaN in YMMH.
    const auto& eq128 = fp_op({0xc4,0xa1,0x70,0xc2,0x44,0x47,0x01,0x00});
    const auto& eq256 = fp_op({0xc4,0xa1,0x74,0xc2,0x44,0x47,0x01,0x00});
    for (bool reverse : {false, true}) {
        const auto& left = reverse ? y : x;
        const auto& right = reverse ? x : y;
        packed(eq128, left, right, PS{yes,yes}, 0, 16);
        packed(eq256, left, right, PS{yes,yes,0,0,0,0,yes,yes}, 1, 32);
    }
    const auto& le = fp_op({0xc5,0xf4,0xc2,0xc2,0x02});
    packed(le, PS{}, PS{pos,neg,sign,0x7fc01234,neg,pos,0,sign},
           PS{yes,0,yes,0,0,yes,yes,yes}, 1);
    // Ordinary inputs exercise packed compares. A subnormal in the last
    // lane alone requires the checked denormal flag.
    constexpr uint32_t inf = 0x7f800000;
    PS ordered{0, pos, neg, inf, sign | inf, 0, sign, pos};
    packed(eq256, ordered, y, PS{yes,yes,0,0,0,0,yes,yes}, 0, 32);
    packed(le, ordered, y, PS{yes,yes,yes,0,yes,yes,yes,yes}, 0);
    packed(le, y, ordered, PS{yes,yes,0,yes,0,0,yes,yes}, 0);
    ordered.back() = 1;
    packed(eq256, ordered, y, PS{yes,yes,0,0,0,0,yes,0}, 2, 32);
}
