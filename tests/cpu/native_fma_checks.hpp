// Exercise generated bodies against exact residuals independently of the
// common checked FMA helper. Scalar lanes 1..N must retain the old destination.
void check_fma() {
    auto trial = []<class Value>(unsigned opcode, Value d, Value l, Value r,
                                 Value expected, bool alias = false, unsigned flags = 0) {
        constexpr bool packed = sizeof(Value) == 32;
        constexpr bool single = std::is_same_v<Value, float> || std::is_same_v<Value, std::array<float, 8>>;
        constexpr uint8_t control = (single ? 0x71 : 0xf1) | (packed ? 4 : 0);
        const auto& op = fp_op({0xc4, 0xe2, control, uint8_t(opcode), uint8_t(alias ? 0xc0 : 0xc2)});
        auto put = [](State& s, unsigned reg, const Value& v) {
            if constexpr (packed) {
                std::memcpy(s.lo[reg], v.data(), 16);
                std::memcpy(s.hi[reg], v.data() + v.size() / 2, 16);
            } else std::memcpy(s.lo[reg], &v, sizeof(v));
        };
        for (unsigned mode : {0x1f84u, 0x1fa4u, 0x9fc4u, 0x3f80u, 0x1f00u}) {
            Model m;
            m.mxcsr = mode;
            m.scoped_ss = true;
            m.flags = 0x8d7;
            std::memset(m.lo[0], 0xa5, 16);
            std::memset(m.hi[0], 0x5a, 16);
            put(m, 0, d);
            put(m, 1, l);
            put(m, 2, r);
            State want = m;
            const bool accept = mode != 0x3f80 && mode != 0x1f00;
            if (accept) {
                put(want, 0, expected);
                if constexpr (!packed) std::memset(want.hi[0], 0, 16);
                want.modified = 1;
                want.mxcsr |= flags;
            }
            op.run(m);
            if (m.ok != accept || !(want == m)) throw std::runtime_error(op.name);
        }
    };
    auto residuals = [&]<class Float>(Float eps) {
        auto scaled = [](Float x, Float step) {
            std::array<Float, 32 / sizeof(Float)> v;
            for (auto& lane : v) { lane = x; x *= step; }
            return v;
        };
        const Float a = 1 + eps, b = 1 - eps;
        // In lane i the product and residual both scale exactly by 8^i.
        const auto x = scaled(a, 2), y = scaled(b, 4);
        // Alternate exact cancellation in both directions. Opcode bit 0
        // changes the first lane from subtract to add, not the vector width.
        for (unsigned parity : {0u, 1u}) {
            auto z = scaled(Float{1}, 8);
            for (unsigned i = 0; i < z.size(); ++i)
                if ((i & 1) != parity) z[i] = -z[i];
            const auto expected = scaled(-eps * eps, 8);
            trial(0x96 + parity, x, z, y, expected);
            trial(0xa6 + parity, y, x, z, expected);
            trial(0xb6 + parity, z, x, y, expected);
        }
        for (unsigned signs : {0u, 2u, 4u, 6u}) {
            // (1+eps)*(1-eps) rounds to 1 separately. The fused result
            // after exact cancellation is +/-eps^2 in either precision.
            const Float product = signs & 4 ? -1 : 1;
            const Float c = signs & 2 ? product : -product;
            const Float result = -product * eps * eps;
            trial(0x99 + signs, a, c, b, result); // 132
            trial(0xa9 + signs, b, a, c, result); // 213
            trial(0xb9 + signs, c, a, b, result); // 231
            const auto z = scaled(c, 8), expected = scaled(result, 8);
            trial(0x98 + signs, x, z, y, expected);
            trial(0xa8 + signs, y, x, z, expected);
            trial(0xb8 + signs, z, x, y, expected);
        }
        // VFMADD213PS with the old destination as addend gives x*(1-b).
        if constexpr (sizeof(Float) == 4)
            trial(0xa8, x, scaled(-b, 1), {}, scaled(a * eps, 2), true);
    };
    residuals(0x1p-23f);
    residuals(0x1p-52);
    // Only the high bank overflows and signals invalid. A sticky precision
    // flag must not let the low bank qualify the entire VFMADD231PD.
    using Doubles = std::array<double, 4>;
    trial(0xb8, Doubles{1, -0., 0, 0}, Doubles{2, -0., 0x1p512, 0},
          Doubles{3, 1, 0x1p512, std::numeric_limits<double>::infinity()},
          Doubles{7, -0., std::numeric_limits<double>::infinity(),
                  std::bit_cast<double>(0xfff8000000000000ULL)}, false, 0x29);
    trial(0x99, 2.f, 5.f, 7.f, 9.f, true); // dst * dst + lhs
    trial(0xbd, 2.f, 3.f, 7.f, -4.f, true); // dst - lhs * dst
    trial(0x9d, std::bit_cast<float>(0xff800123u), 1.f, 2.f,
          std::bit_cast<float>(0xffc00123u), false, 1);
}
