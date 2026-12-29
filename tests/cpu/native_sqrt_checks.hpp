// Independent ISA checks for the approximate instructions and exceptional
// cases. The differential oracle shares the integer approximation kernels.
void check_sqrt() {
    // In-place estimates must satisfy the error bound in each bank, even
    // with DAZ, FTZ, directed rounding and a pre-existing sticky flag.
    constexpr std::array<float, 8> inputs{0x1p-126f, 0.1f, 1, 2, 3, 123.5f, 0.125f, 0x1p126f};
    for (uint8_t opcode : {0x52, 0x53}) {
        const auto& op = fp_op({0xc5, 0xfc, opcode, 0xc0});
        Model v;
        v.mxcsr = 0xdf84;
        std::memcpy(v.lo[0], inputs.data(), 16);
        std::memcpy(v.hi[0], inputs.data() + 4, 16);
        op.run(v);
        if (!v.ok || v.mxcsr != 0xdf84 || v.modified != 1) throw std::runtime_error(op.name);
        const auto output = fp::lanes<32, float>(v, 0);
        for (unsigned i = 0; i < inputs.size(); ++i) {
            const double scale = opcode == 0x52 ? std::sqrt(double(inputs[i])) : double(inputs[i]);
            if (!(std::abs(output[i] * scale - 1) <= 1.5 * 0x1p-12)) throw std::runtime_error(op.name);
        }
    }
    // Indexed VSQRTPS reads all 32 bytes, with no partial result or flags
    // when the last byte is inaccessible.
    const auto& indexed = fp_op({0xc4, 0xa1, 0x7c, 0x51, 0x44, 0x47, 1});
    for (unsigned over = 0; over <= 1; ++over) {
        Model v;
        v.mxcsr = 0x1fa0;
        v.r[8] = 9;
        v.r[7] = data + v.bytes.size() - 32 - 2*v.r[8] - 1 + over;
        constexpr float squares[]{1, 4, 9, 16, 25, 36, 49, 64};
        std::memcpy(v.bytes.data() + v.bytes.size() - 32, squares, 32);
        State expected = v;
        if (!over) {
            constexpr float roots[]{1, 2, 3, 4, 5, 6, 7, 8};
            std::memcpy(expected.lo[0], roots, 16);
            std::memcpy(expected.hi[0], roots + 4, 16);
            expected.modified = 1;
        }
        indexed.run(v);
        if (v.ok != !over || !(v == expected)) throw std::runtime_error(indexed.name);
    }
    // An invalid operand in the high bank contributes to MXCSR, including
    // when the packed double result overwrites its source.
    {
        Model v;
        v.mxcsr = 0x1f84;
        v.lo[0][0] = std::bit_cast<uint64_t>(9.0);
        v.lo[0][1] = std::bit_cast<uint64_t>(-0.0);
        v.hi[0][0] = std::bit_cast<uint64_t>(25.0);
        v.hi[0][1] = std::bit_cast<uint64_t>(-1.0);
        fp_op({0xc5, 0xfd, 0x51, 0xc0}).run(v);
        if (!v.ok || v.mxcsr != 0x1f85 || v.lo[0][0] != std::bit_cast<uint64_t>(3.0) ||
            v.lo[0][1] != std::bit_cast<uint64_t>(-0.0) || v.hi[0][0] != std::bit_cast<uint64_t>(5.0) ||
            v.hi[0][1] != 0xfff8000000000000)
            throw std::runtime_error("packed double root alias or invalid");
    }
    Model m;
    m.scoped_ss = true;
    m.mxcsr = 0xdf84;
    for (float x : {0x1p-126f, 0.1f, 1.0f, 2.0f, 123.5f, 0x1p+126f}) {
        m.lo[2][0] = std::bit_cast<uint32_t>(x);
        m.lo[1][0] = 0xaabbccdd00000000;
        m.lo[1][1] = ~0ULL;
        m.hi[0][1] = ~0ULL;
        for (bool root : {false, true}) {
            if (root) fp::estimate<true, true>(m, 0, 2, 1);
            else fp::estimate<false, true>(m, 0, 2, 1);
            const double value = std::bit_cast<float>(uint32_t(m.lo[0][0]));
            const double scale = root ? std::sqrt(double(x)) : double(x);
            if (!(std::abs(value * scale - 1) <= 1.5 * 0x1p-12) ||
                m.lo[0][0] >> 32 != 0xaabbccdd || m.lo[0][1] != ~0ULL ||
                m.hi[0][1] || m.mxcsr != 0xdf84)
                throw std::runtime_error("reciprocal error bound or scalar merge");
        }
    }
    // Negative denormal, negative normal, signaling NaN, infinity.
    m.lo[2][0] = 0xbf80000080000001;
    m.lo[2][1] = 0x7f8000007f801234;
    fp::estimate<true, false>(m, 0, 2, 0);
    if (m.lo[0][0] != 0xffc00000ff800000 || m.lo[0][1] != 0x7fc01234 || m.mxcsr != 0xdf84)
        throw std::runtime_error("reciprocal square root exceptions");

    m.mxcsr = 0x1fc4; // DAZ preserves the sign of a negative subnormal.
    if (!fp::square_root<uint32_t, false, false>(m, 2, 2, 0) ||
        m.lo[2][0] != 0xffc0000080000000 || m.lo[2][1] != 0x7f8000007fc01234 || m.mxcsr != 0x1fc5)
        throw std::runtime_error("packed root exceptions");
    m.mxcsr = 0x1f80;
    m.lo[0][0] = 0x4000000000000000;
    m.lo[1][1] = 0x7ff0000000000001; // Inactive sNaN must not raise invalid.
    if (!fp::square_root<uint64_t, false, true>(m, 0, 0, 1) ||
        m.lo[0][0] != 0x3ff6a09e667f3bcd || m.lo[0][1] != m.lo[1][1] || m.mxcsr != 0x1fa0)
        throw std::runtime_error("scalar root alias or precision");
    m.mxcsr = 0x3f80; // Directed rounding is handled on the checked path.
    const State before = m;
    if (fp::square_root<uint64_t, false, true>(m, 0, 0, 1) || !(before == m))
        throw std::runtime_error("root mode refusal changed state");
    uint64_t x = 0x4000000000000000;
    if (!sqrt_lanes(&x, 1, m.mxcsr) || x != 0x3ff6a09e667f3bcc || m.mxcsr != 0x3fa0)
        throw std::runtime_error("checked directed square root");
}
