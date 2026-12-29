void check_packed_integer() {
    using Bytes = std::array<uint8_t, 32>;
    using Dwords = std::array<uint32_t, 8>;
    using Qwords = std::array<uint64_t, 4>;
    using Signed = std::array<int64_t, 4>;
    enum class Source { reg, memory, indexed };
    auto trial = [](std::initializer_list<uint8_t> bytes, auto left, auto right, auto result,
                    Source source = Source::reg) {
        const auto& op = fp_op(bytes);
        auto put = [](State& state, unsigned reg, auto lanes) {
            const auto words = std::bit_cast<Qwords>(lanes);
            std::memcpy(state.lo[reg], words.data(), 16);
            std::memcpy(state.hi[reg], words.data() + 2, 16);
        };
        Model m;
        put(m, 1, left);
        if (source == Source::reg) put(m, 2, right);
        else {
            m.r[7] = data + 32;
            m.r[8] = 2;
            const auto offset = source == Source::indexed ? 32 + m.r[8]*2 + 1 : 32;
            std::memcpy(m.bytes.data() + offset, right.data(), sizeof(right));
        }
        m.flags = 0x8d7;
        m.mxcsr = 0x9fc4;
        m.hi[0][0] = m.hi[0][1] = ~0ULL;
        State expected = m;
        put(expected, 0, result);
        expected.modified = 1;
        op.run(m);
        if (!m.ok || m.accessed != (source != Source::reg) || !(m == expected))
            throw std::runtime_error(op.name);
    };
    // Negating -128 wraps. Pair products use unsigned * signed bytes and
    // saturate in both directions only after summing the two products.
    constexpr Bytes lhs{255, 255, 255, 255, 128, 128, 127, 1};
    constexpr Bytes rhs{127, 127, 128, 128, 255, 0, 1, 128};
    trial({0xc4,0xe2,0x71,0x08,0xc2}, lhs, rhs, Bytes{255, 255, 1, 1, 128, 0, 127, 255});
    trial({0xc4,0xe2,0x71,0x04,0xc2}, lhs, rhs, std::array<int16_t, 16>{32767, -32768, -128, -1});

    // VPHADDD places the left pair sums before the right sums in each 128-bit half.
    trial({0xc4,0xe2,0x75,0x02,0xc2}, Dwords{UINT32_MAX,2,10,20,100,3,0x80000000,0x80000000},
          Dwords{1,2,4,8,16,32,64,128}, Dwords{1,30,3,12,103,0,48,192});
    constexpr Qwords a{0x7f80ffff,1,0xff}, b{0x01800101,2,1};
    trial({0xc4,0xa1,0x75,0xfc,0x44,0x47,1}, a, b, Qwords{0x80000000,3}, Source::indexed); // VPADDB
    trial({0xc5,0xf1,0xd8,0xc2}, a, b, Qwords{0x7e00fefe}); // VPSUBUSB XMM
    trial({0xc5,0xf5,0xd8,0xc2}, a, b, Qwords{0x7e00fefe,0,0xfe});
    constexpr uint64_t top = 1ULL << 63;
    trial({0xc4,0xa1,0x75,0xfb,0x44,0x47,1}, Qwords{0,4,1,0}, Qwords{1,2,2,top},
          Qwords{UINT64_MAX,2,UINT64_MAX,top}, Source::indexed); // VPSUBQ
    trial({0xc5,0xf5,0xd5,0x07}, Dwords{0x8000ffff,0,0,0,0x1234}, Dwords{0x00020002,0,0,0,0x10},
          Dwords{0xfffe,0,0,0,0x2340}, Source::memory); // VPMULLW
    constexpr Dwords input{0x80000000,UINT32_MAX,0,42,0xfffffffe,0,0x80000000};
    constexpr Dwords magnitude{0x80000000,1,0,42,2,0,0x80000000};
    trial({0xc4,0xe2,0x7d,0x1e,0x07}, Dwords{}, input, magnitude, Source::memory); // VPABSD
    trial({0xc4,0xa2,0x7d,0x1e,0x44,0x47,1}, Dwords{}, input, magnitude, Source::indexed);

    // The same low bytes represent different signed and unsigned source lanes.
    constexpr Qwords narrow{0xffff807f};
    trial({0xc4,0xa2,0xf9,0x22,0x44,0x47,1}, Qwords{}, narrow, Signed{127,-128}, Source::indexed);
    trial({0xc4,0xa2,0xf9,0x24,0x44,0x47,1}, Qwords{}, narrow, Signed{-32641,-1}, Source::indexed);
    trial({0xc4,0xa2,0xf9,0x34,0x44,0x47,1}, Qwords{}, narrow, Qwords{0x807f,0xffff}, Source::indexed);
    trial({0xc4,0xe2,0xf5,0x45,0x07}, Qwords{7,top,UINT64_MAX,UINT64_MAX},
          Qwords{0,63,64,1ULL << 32}, Qwords{7,1}, Source::memory); // VPSRLVQ uses all 64 count bits
}
