// Independent expectations for conversions whose reference path shares
// the native rounding helpers.
void check_conversions() {
    auto execute = [](Model& m, std::initializer_list<uint8_t> bytes) {
        m.ok = false;
        fp_op(bytes).run(m);
        return m.ok;
    };
    auto rounded = [&](double value, unsigned mode, uint32_t expected, unsigned flags) {
        Model m;
        m.scoped_ss = true;
        m.mxcsr = mode;
        m.r[0] = ~0ULL;
        m.lo[2][0] = std::bit_cast<uint64_t>(value);
        if (!execute(m, {0xc5, 0xfb, 0x2d, 0xc2}) || m.r[0] != expected || m.mxcsr != (mode | flags))
            throw std::runtime_error("VCVTSD2SI range or rounding");
    };
    rounded(2.5, 0x1f84, 2, 32);
    rounded(-3.5, 0x1f80, 0xfffffffcu, 32);
    rounded(-2.1, 0x3f80, 0xfffffffdu, 32);
    rounded(2.1, 0x5f80, 3, 32);
    rounded(2.9, 0x7f80, 2, 32);
    rounded(2147483647.5, 0x1f80, 0x80000000, 1);
    rounded(-2147483648.5, 0x1f80, 0x80000000, 32);
    rounded(0x1p-1074, 0x5fc0, 0, 0);
    rounded(0x1p-1074, 0x5f80, 1, 32);

    // Last four accessible bytes. A scalar input never consumes the
    // remaining source lanes. Only the explicit merge operand supplies them.
    {
        Model s;
        s.r[7] = data + s.bytes.size() - 4;
        s.lo[1][0] = 0x1234567800000000;
        s.lo[1][1] = 0x7ff0000000000001;
        s.hi[0][1] = UINT64_MAX;
        s.mxcsr = 0x5f80;
        uint32_t bits = 0xbe800000; // -0.25 rounds to -0 towards +infinity.
        std::memcpy(s.bytes.end()-4, &bits, 4);
        if (!execute(s, {0xc4,0xe3,0x71,0x0a,0x07,4}) || s.mxcsr != 0x5fa0 ||
            s.lo[0][0] != 0x1234567880000000 || s.lo[0][1] != s.lo[1][1] || s.hi[0][1])
            throw std::runtime_error("VROUNDSS directed signed zero or merge");
        bits = 0x7f800001; // Signaling NaN, including the low payload bit.
        std::memcpy(s.bytes.end()-4, &bits, 4);
        s.mxcsr = 0x1f00;
        const State before = s;
        if (execute(s, {0xc5,0xf2,0x5a,0x07}) || !(s == before))
            throw std::runtime_error("VCVTSS2SD unmasked invalid");
        s.mxcsr = 0x1f80;
        if (!execute(s, {0xc5,0xf2,0x5a,0x07}) || s.mxcsr != 0x1f81 ||
            s.lo[0][0] != 0x7ff8000020000000 || s.lo[0][1] != s.lo[1][1])
            throw std::runtime_error("VCVTSS2SD signaling NaN or merge");
    }

    auto single = [&](uint32_t bits, uint32_t mode, uint32_t expected, uint32_t flags) {
        for (bool scoped : {false, true}) {
            Model m;
            m.scoped_ss = scoped;
            m.r[7] = data + m.bytes.size() - 4;
            m.lo[2][0] = 0x7f80000100000000 | bits; // Inactive sNaN.
            std::memcpy(m.bytes.end() - 4, &bits, 4);
            for (uint8_t src : {0xc2, 0x07}) {
                m.mxcsr = mode;
                m.r[0] = UINT64_MAX;
                if (!execute(m, {0xc5, 0xfa, 0x2d, src}) || m.r[0] != expected ||
                    m.mxcsr != (mode | (scoped ? flags : 0)))
                    throw std::runtime_error("VCVTSS2SI width, rounding or flags");
            }
        }
    };
    single(0x40200000, 0x1f84, 2, 32); // +2.5, nearest-even
    single(0xc0200000, 0x3f80, -3u, 32);
    single(0x40200000, 0x5f80, 3, 32);
    single(0xc0600000, 0x7f80, -3u, 32);
    single(1, 0x5f80, 1, 32);
    single(1, 0x5fc0, 0, 0);
    single(0xcf000000, 0x1f80, 0x80000000, 0); // INT_MIN is exact.
    for (uint32_t bits : {0x4f000000u, 0xcf000001u, 0x7f800000u, 0xff800000u, 0x7fc01234u, 0x7f800001u})
        single(bits, 0x1f80, 0x80000000, 1);

    Model m;
    m.scoped_ss = true;
    // An in-place conversion reads both banks before either is overwritten.
    m.mxcsr = 0x1f84;
    m.lo[0][0] = 0xc060000040200000;
    m.lo[0][1] = 0xcf0000004f000000;
    m.hi[0][0] = 0x7fc012347f800000;
    m.hi[0][1] = 0x4effffffbfc00000;
    if (!execute(m, {0xc5, 0xfd, 0x5b, 0xc0}) || m.mxcsr != 0x1fa5 ||
        m.lo[0][0] != 0xfffffffc00000002 || m.lo[0][1] != 0x8000000080000000 ||
        m.hi[0][0] != 0x8000000080000000 || m.hi[0][1] != 0x7fffff80fffffffe)
        throw std::runtime_error("VCVTPS2DQ lanes or sticky flags");
    // Half subnormals stay exact under DAZ. An upper-lane sNaN quiets.
    m.mxcsr = 0x9fc0;
    m.lo[0][0] = 0xfc003c0080000001;
    m.lo[0][1] = 0xc1007bff7c017e01;
    if (!execute(m, {0xc4, 0xe2, 0x7d, 0x13, 0xc0}) || m.mxcsr != 0x9fc1 ||
        m.lo[0][0] != 0x8000000033800000 || m.lo[0][1] != 0xff8000003f800000 ||
        m.hi[0][0] != 0x7fc020007fc02000 || m.hi[0][1] != 0xc0200000477fe000)
        throw std::runtime_error("VCVTPH2PS wide alias");

    m.mxcsr = 0x5f84; // Towards +infinity, existing sticky divide-by-zero.
    m.r[7] = data + m.bytes.size() - 16;
    constexpr int32_t ints[]{16777217, -16777217, INT32_MIN, INT32_MAX};
    std::memcpy(m.bytes.end() - 16, ints, 16);
    if (!execute(m, {0xc5, 0xf8, 0x5b, 0x07}) || m.lo[0][0] != 0xcb8000004b800001 ||
        m.lo[0][1] != 0x4f000000cf000000 || m.mxcsr != 0x5fa4)
        throw std::runtime_error("VCVTDQ2PS directed ties");

    // Last eight accessible bytes. Check both directions and refusal before
    // any write on a crossing, a protected destination or unmasked invalid.
    m.r[7] += 8;
    m.mxcsr = 0x5f84;
    m.lo[2][0] = 0xbf8010003f801000;
    m.lo[2][1] = 0x800000003f800000;
    auto store = [&] { return execute(m, {0xc4, 0xe3, 0x79, 0x1d, 0x17, 4}); };
    auto load = [&] { return execute(m, {0xc4, 0xe2, 0x79, 0x13, 0x07}); };
    if (!store() || m.mxcsr != 0x5fa4 || !load() ||
        m.lo[0][0] != 0xbf8000003f802000 || m.lo[0][1] != 0x800000003f800000)
        throw std::runtime_error("F16C exact-width memory");
    ++m.r[7];
    State before = m;
    if (store() || load() || !(before == m)) throw std::runtime_error("F16C crossing");
    --m.r[7];
    m.lo[2][0] = 0x7f800001;
    m.readonly = true;
    before = m;
    if (store() || !(before == m)) throw std::runtime_error("F16C protected write");
    m.readonly = false;
    m.mxcsr = 0x1f00;
    before = m;
    if (store() || !(before == m)) throw std::runtime_error("F16C unmasked invalid");
}
