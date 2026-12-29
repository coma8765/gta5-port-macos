// Exercise generated bodies against exact residuals independently of the
// common checked FMA helper. Scalar lanes 1..N must retain the old destination.
void check_fma() {
    auto trial = []<class Float>(unsigned opcode, Float d, Float l, Float r,
                                 Float expected, bool alias = false, unsigned flags = 0) {
        const auto& op = fp_op({0xc4, 0xe2, uint8_t(sizeof(Float) == 4 ? 0x71 : 0xf1),
                                uint8_t(opcode), uint8_t(alias ? 0xc0 : 0xc2)});
        for (unsigned mode : {0x1f84u, 0x1fa4u, 0x9fc4u, 0x3f80u, 0x1f00u}) {
            Model m;
            m.mxcsr = mode;
            m.scoped_ss = true;
            m.flags = 0x8d7;
            std::memset(m.lo[0], 0xa5, 16);
            std::memset(m.hi[0], 0x5a, 16);
            std::memcpy(m.lo[0], &d, sizeof(d));
            std::memcpy(m.lo[1], &l, sizeof(l));
            std::memcpy(m.lo[2], &r, sizeof(r));
            State want = m;
            const bool accept = mode != 0x3f80 && mode != 0x1f00;
            if (accept) {
                std::memcpy(want.lo[0], &expected, sizeof(expected));
                std::memset(want.hi[0], 0, 16);
                want.modified = 1;
                want.mxcsr |= flags;
            }
            op.run(m);
            if (m.ok != accept || !(want == m)) throw std::runtime_error(op.name);
        }
    };
    auto residuals = [&]<class Float>(Float eps) {
        const Float a = 1 + eps, b = 1 - eps;
        for (unsigned signs : {0u, 2u, 4u, 6u}) {
            // (1+eps)*(1-eps) rounds to 1 separately. The fused result
            // after exact cancellation is +/-eps^2 in either precision.
            const Float product = signs & 4 ? -1 : 1;
            const Float c = signs & 2 ? product : -product;
            const Float result = -product * eps * eps;
            trial(0x99 + signs, a, c, b, result); // 132
            trial(0xa9 + signs, b, a, c, result); // 213
            trial(0xb9 + signs, c, a, b, result); // 231
        }
    };
    residuals(0x1p-23f);
    residuals(0x1p-52);
    trial(0x99, 2.f, 5.f, 7.f, 9.f, true); // dst * dst + lhs
    trial(0xbd, 2.f, 3.f, 7.f, -4.f, true); // dst - lhs * dst
    trial(0x9d, std::bit_cast<float>(0xff800123u), 1.f, 2.f,
          std::bit_cast<float>(0xffc00123u), false, 1);
}
