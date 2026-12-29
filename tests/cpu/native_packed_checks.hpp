void check_byte_pairs() {
    using Bytes = std::array<uint8_t, 16>;
    constexpr Bytes lhs{255, 255, 255, 255, 128, 128, 127, 1};
    constexpr Bytes rhs{127, 127, 128, 128, 255, 0, 1, 128};
    auto trial = [&](uint8_t opcode, auto result) {
        const auto& op = fp_op({0xc4, 0xe2, 0x71, opcode, 0xc2});
        Model m;
        std::memcpy(m.lo[1], lhs.data(), 16);
        std::memcpy(m.lo[2], rhs.data(), 16);
        m.hi[0][0] = m.hi[0][1] = ~0ULL;
        State expected = m;
        std::memcpy(expected.lo[0], result.data(), 16);
        expected.hi[0][0] = expected.hi[0][1] = 0;
        expected.modified = 1;
        op.run(m);
        if (!m.ok || !(m == expected)) throw std::runtime_error(op.name);
    };
    // Negating -128 wraps. Pair products use unsigned * signed bytes and
    // saturate in both directions only after summing the two products.
    trial(0x08, Bytes{255, 255, 1, 1, 128, 0, 127, 255});
    trial(0x04, std::array<int16_t, 8>{32767, -32768, -128, -1});
}
