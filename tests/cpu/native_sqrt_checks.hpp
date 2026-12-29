// Independent ISA checks for the approximate instructions and exceptional
// cases. The differential oracle shares the integer approximation kernels.
void check_sqrt() {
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
