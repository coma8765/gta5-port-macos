void check_dot() {
    using Lanes = std::array<uint32_t, 4>;
    constexpr uint32_t one = 0x3f800000, snan = 0x7f800001;
    auto trial = [](uint8_t mask, Lanes lhs, Lanes rhs, Lanes output, unsigned flags) {
        // Aliased destination. Run with and without sticky precision to cover
        // the guarded NEON path as well as the independently rounded steps.
        const auto& op = fp_op({0xc4, 0xe3, 0x71, 0x40, 0xca, mask});
        for (auto mode : {0x1f84u, 0x1fa4u, 0x3f80u, 0x1f00u}) {
            Model m;
            m.scoped_ss = true;
            m.mxcsr = mode;
            m.hi[1][1] = ~0ULL;
            std::memcpy(m.lo[1], lhs.data(), 16);
            std::memcpy(m.lo[2], rhs.data(), 16);
            State expected = m;
            const bool accept = mode == 0x1f84 || mode == 0x1fa4;
            if (accept) {
                std::memcpy(expected.lo[1], output.data(), 16);
                expected.hi[1][1] = 0;
                expected.modified = 2;
                expected.mxcsr |= flags;
            }
            op.run(m);
            if (m.ok != accept || !(m == expected)) throw std::runtime_error(op.name);
        }
    };
    constexpr Lanes ones{one, one, one, one};
    trial(0x55, {one, snan, 0x40000000, snan}, ones, {0x40400000, 0, 0x40400000, 0}, 0);
    trial(0x0f, ones, {snan, snan, snan, snan}, {}, 0);
    trial(0x10, {snan}, ones, {}, 1); // output mask cannot suppress invalid
    trial(0xff, {0x4e800000, one, 0xce800000, one}, ones, {}, 32); // pairwise cancellation
    trial(0xf1, {one+1, 0xbf800000}, {one-2, one}, {}, 32); // product rounds to 1 before cancellation
}

void check_packed_math() {
    using Single = std::array<float, 4>;
    using Double = std::array<double, 2>;
    using Wide = std::array<double, 4>;
    auto trial = [](std::initializer_list<uint8_t> bytes, auto left, auto right, auto result, unsigned flags = 0) {
        const auto& op = fp_op(bytes);
        for (auto mode : {0x1f80u, 0x1fa0u}) {
            Model m;
            m.mxcsr = mode;
            m.scoped_ss = true;
            std::memcpy(m.lo[1], left.data(), 16);
            std::memcpy(m.lo[2], right.data(), 16);
            if constexpr (sizeof(left) == 32) {
                std::memcpy(m.hi[1], left.data()+2, 16);
                std::memcpy(m.hi[2], right.data()+2, 16);
            }
            op.run(m);
            if (!m.ok || std::memcmp(m.lo[0], result.data(), 16) || m.mxcsr != (mode | flags))
                throw std::runtime_error(op.name);
            if constexpr (sizeof(result) == 32)
                if (std::memcmp(m.hi[0], result.data()+2, 16)) throw std::runtime_error(op.name);
        }
    };
    trial({0xc5, 0xf3, 0x7c, 0xc2}, Single{1,2,4,8}, Single{3,6,9,12}, Single{3,12,9,21});
    trial({0xc5, 0xf3, 0x7d, 0xc2}, Single{1,2,4,8}, Single{3,6,9,12}, Single{-1,-4,-3,-3});
    trial({0xc5, 0xf3, 0xd0, 0xc2}, Single{1,2,4,8}, Single{3,6,9,12}, Single{-2,8,-5,20});
    trial({0xc5, 0xf1, 0xd0, 0xc2}, Double{1,2}, Double{3,6}, Double{-2,8});
    trial({0xc5, 0xf5, 0xd0, 0xc2}, Wide{1,2,4,8}, Wide{3,6,9,12}, Wide{-2,8,-5,20});
    trial({0xc5, 0xf5, 0x59, 0xc2}, Wide{2,0,3,-4}, Wide{3,-2,-5,-6}, Wide{6,-0.0,-15,24});
    trial({0xc5, 0xf5, 0x5e, 0xc2}, Wide{3,0,5,-6}, Wide{2,-2,-2,-4}, Wide{1.5,-0.0,-2.5,1.5});
    trial({0xc5, 0xf1, 0x59, 0xc2}, Double{2,0}, Double{3,-2}, Double{6,-0.0});
    trial({0xc5, 0xf1, 0x5e, 0xc2}, Double{3,0}, Double{2,-2}, Double{1.5,-0.0});
    trial({0xc5, 0xf1, 0x5e, 0xc2}, Double{1,0}, Double{0,0},
          Double{std::numeric_limits<double>::infinity(),std::bit_cast<double>(0xfff8000000000000ULL)}, 5);
}
